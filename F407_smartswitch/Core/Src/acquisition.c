#include "acquisition.h"
#include "debug_log.h"
#include "supervisor.h"
#include "power_quality.h"
#include "pq_history.h"
#include "storage.h"
#include "surge.h"
#include "control.h"
#include "main.h"
#include "FreeRTOS.h"
#include "task.h"
#include "cmsis_os2.h"
#include <math.h>
#include <string.h>

/* Register-level driver: MX_ADC2_Init() still runs (it configures ADC2 GPIO as analog
 * through HAL_ADC_MspInit), but this file reprograms ADC1/ADC2 from scratch and never
 * uses the HAL ADC state machine. ADC2's own DMA (DMA2 Stream3) is left disabled: in
 * dual mode the common data register is read by the ADC1 request (DMA2 Stream0 ch0). */

#define SAMPLE_HZ        6400U
#define RANKS            5U
#define HALF_SAMPLES     64U                       /* 10 ms */
#define BUF_WORDS        (2U * HALF_SAMPLES * RANKS)
#define HALVES_PER_WINDOW 100U                     /* 1 s */
#define STALL_MS         50U
#define STALE_MS         2500U
#define RESTART_GAP_MS   1000U
#define RAIL_SETTLE_MS   1000U
#define ADC_LOW_RAIL     8U
#define ADC_HIGH_RAIL    4087U
#define TIM3_ARR         (84000000U / SAMPLE_HZ - 1U)   /* APB1 timer clock 84 MHz */
#define ADC_EXTSEL_T3_TRGO 8U
#if ACQ_FAST
#define TIM8_HZ          168000000U                     /* APB2 timer clock */
#define TIM8_ARR         (TIM8_HZ / (SAMPLE_HZ * ACQ_DECIM) - 1U)   /* 1311: ~128 kHz */
#define ADC_EXTSEL_T8_TRGO 14U
#define FAST_HALF_SEQ    160U                           /* 1.25 ms = 8 decimated samples */
#define FAST_WORDS       (2U * FAST_HALF_SEQ * RANKS)
#endif

/* Nominal scaling (VREF+ = 3.000 V). cal_version 0 = not calibrated. */
#define VOLT_PER_COUNT   (3.0f / 4096.0f)
#define AC_SCALE_X10     (VOLT_PER_COUNT * 200.1f * 10.0f)  /* (P-N) volts x 200.1 = line V */
#define CT_MA_PER_COUNT  7.33f
#define FAILSAFE_COUNTS  (-2730)                             /* (P-N) < -2.0 V: AMC fail-safe */

/* 6.4 kHz samples, one word = ADC2 << 16 | ADC1. ACQ_FAST 0: DMA target (plain SRAM,
 * never CCM). ACQ_FAST 1: written by the DMA interrupt from fastBuf (the DMA target). */
static volatile uint32_t buf[BUF_WORDS] __attribute__((aligned(4)));
#if ACQ_FAST
static volatile uint32_t fastBuf[FAST_WORDS] __attribute__((aligned(4)));
static uint32_t slowPos;                 /* next sample slot in buf, 0 .. 2 x HALF_SAMPLES - 1 */
static volatile uint32_t railBits;       /* bit ch: line P/N hit a rail, bit 4: CT (ISR -> task) */
static volatile uint32_t isrCycMax, isrCycSum, isrCalls;   /* DMA interrupt cost (DWT cycles) */
/* Surge detector (ISR side). fastSeq = index of the first fast sequence of the next DMA half. */
static volatile uint32_t fastSeq;
static volatile uint8_t surgeEnMask;     /* lines to watch, set by the task (0 = detector off) */
static SurgeRaw det;                     /* event being built */
static bool detActive, detQuiet;         /* detQuiet: after a forced end, wait for 10 ms below threshold */
static uint32_t detLastOver;             /* last fast sample above threshold (any line) */
static uint16_t detRun[ACQ_AC_CHANNELS]; /* consecutive samples above threshold per line */
static uint8_t ctRun;                    /* consecutive DMA halves with the CT at a rail */
static volatile uint8_t surgeTestHalves; /* > 0: self-test, threshold lowered for this many halves */
#define SURGE_Q 8U
static SurgeRaw surgeQ[SURGE_Q];
static volatile uint32_t surgeQHead, surgeQTail, surgeQLost;
#endif

static TaskHandle_t task;
static StaticTask_t tcb;
static StackType_t stack[640] __attribute__((section(".ccmram")));

static volatile uint32_t halvesDone;
static volatile bool dmaError;

typedef struct {
  int32_t sum[ACQ_AC_CHANNELS];
  uint64_t sumsq[ACQ_AC_CHANNELS];
  bool rail[ACQ_AC_CHANNELS];      /* any P or N sample at an ADC rail */
  uint32_t ctSum;
  uint64_t ctSumsq;
  bool ctRail;
  uint32_t vbatSum;
  uint32_t count;
  uint32_t halves;
} Window;

static Window win;
static AcqSnapshot snap;           /* published copy, guarded by a critical section */
static TickType_t snapTick[ACQ_AC_CHANNELS + 2U];   /* compute time per signal: ac[0..3], ct, vbat */
static PqWindowSetup pqNext;       /* power-quality setup for the next window */
static bool amcFitted = ACQ_AMC_FITTED;
static float ctPhaseDeg = ACQ_CT_PHASE_DEG;
static uint32_t windowsSinceCheckpoint;
#define ENERGY_CHECKPOINT_WINDOWS 600U   /* 10 min */
static int16_t wfV[128], wfI[128];  /* last 128 raw samples (ref line P-N, CT), by cycle phase */
static AcqWaveform wfPub;           /* published, guarded by a critical section */
static float windowFs = (float)SAMPLE_HZ;

/* ---- hardware ------------------------------------------------------------ */

static void hwStop(void)
{
  TIM3->CR1 &= ~TIM_CR1_CEN;
#if ACQ_FAST
  TIM8->CR1 &= ~TIM_CR1_CEN;
#endif
  DMA2_Stream0->CR &= ~DMA_SxCR_EN;
  for (unsigned int i = 0; i < 10000U && (DMA2_Stream0->CR & DMA_SxCR_EN); i++) { }
  ADC1->CR2 &= ~ADC_CR2_ADON;
  ADC2->CR2 &= ~ADC_CR2_ADON;
  ADC1->SR = 0U;
  ADC2->SR = 0U;
  DMA2->LIFCR = DMA_LIFCR_CFEIF0 | DMA_LIFCR_CDMEIF0 | DMA_LIFCR_CTEIF0 | DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTCIF0;
}

static void hwStart(void)
{
  __HAL_RCC_ADC1_CLK_ENABLE();
  __HAL_RCC_ADC2_CLK_ENABLE();
  __HAL_RCC_TIM3_CLK_ENABLE();
#if ACQ_FAST
  __HAL_RCC_TIM8_CLK_ENABLE();
#endif
  __HAL_RCC_DMA2_CLK_ENABLE();
  hwStop();

  /* Common: ADCCLK = PCLK2/4 = 21 MHz, DMA mode 2 (pairs packed in one word),
   * continuous DMA requests, dual regular simultaneous. */
  ADC123_COMMON->CCR = ADC_CCR_ADCPRE_0 | ADC_CCR_DMA_1 | ADC_CCR_DDS | ADC_CCR_MULTI_2 | ADC_CCR_MULTI_1;

#if ACQ_FAST
  /* 15-cycle sampling on every channel: 5 x 27 / 21 MHz = 6.43 us, below the 7.10 us
   * trigger period at the highest tracked frequency (55 Hz). */
  ADC1->SMPR1 = ADC2->SMPR1 = 0x01249249U;
  ADC1->SMPR2 = ADC2->SMPR2 = 0x09249249U;
#else
  /* 480-cycle sampling on every channel: 5 x 492 / 21 MHz = 117 us < 156 us period.
   * Long sampling suits the ~37 kOhm VBAT divider and the CT/AMC RC filters. */
  ADC1->SMPR1 = ADC2->SMPR1 = 0x07FFFFFFU;
  ADC1->SMPR2 = ADC2->SMPR2 = 0x3FFFFFFFU;
#endif
  ADC1->CR1 = ADC2->CR1 = ADC_CR1_SCAN;
  ADC1->SQR1 = ADC2->SQR1 = (RANKS - 1U) << ADC_SQR1_L_Pos;
  ADC1->SQR2 = ADC2->SQR2 = 0U;
  ADC1->SQR3 = (10U << 0) | (0U << 5) | (4U << 10) | (8U << 15) | (6U << 20);
#if ACQ_FAST
  /* rank 5 of ADC2 repeats N1 (low impedance) instead of VBAT: converting the ~36 kOhm VBAT
   * divider 128,000 times a second loads it (sample-cap charge, ~2 % low). VBAT is read
   * by ADC3, slowly, in finishWindow(). */
  ADC2->SQR3 = (12U << 0) | (3U << 5) | (5U << 10) | (9U << 15) | (12U << 20);
#else
  ADC2->SQR3 = (12U << 0) | (3U << 5) | (5U << 10) | (9U << 15) | (13U << 20);
#endif
#if ACQ_FAST
  ADC1->CR2 = ADC_CR2_EXTEN_0 | (ADC_EXTSEL_T8_TRGO << ADC_CR2_EXTSEL_Pos);  /* master: TIM8 TRGO rising */
#else
  ADC1->CR2 = ADC_CR2_EXTEN_0 | (ADC_EXTSEL_T3_TRGO << ADC_CR2_EXTSEL_Pos);  /* master: TIM3 TRGO rising */
#endif
  ADC2->CR2 = 0U;                                                          /* slave follows master */
  ADC1->CR2 |= ADC_CR2_ADON;
  ADC2->CR2 |= ADC_CR2_ADON;
  for (volatile unsigned int i = 0; i < 2000U; i++) { }                   /* tSTAB > 3 us */

  halvesDone = 0U;
  dmaError = false;
  DMA2_Stream0->CR = 0U;
  DMA2_Stream0->PAR = (uint32_t)&ADC123_COMMON->CDR;
#if ACQ_FAST
  __HAL_RCC_ADC3_CLK_ENABLE();
  ADC3->CR2 = 0U;
  ADC3->CR1 = 0U;
  ADC3->SMPR1 = 7U << ((13U - 10U) * 3U);         /* IN13 (PC3, VBAT): 480 cycles */
  ADC3->SQR1 = 0U;                                 /* one conversion */
  ADC3->SQR3 = 13U;
  ADC3->CR2 = ADC_CR2_ADON;
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;   /* DWT cycle counter for the ISR cost */
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
  slowPos = 0U;
  railBits = 0U;
  detActive = false;                 /* an event cut by a restart is dropped */
  detQuiet = false;
  ctRun = 0U;
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) detRun[ch] = 0U;
  DMA2_Stream0->M0AR = (uint32_t)fastBuf;
  DMA2_Stream0->NDTR = FAST_WORDS;
#else
  DMA2_Stream0->M0AR = (uint32_t)buf;
  DMA2_Stream0->NDTR = BUF_WORDS;
#endif
  DMA2_Stream0->FCR = 0U;   /* direct mode */
  DMA2_Stream0->CR = (0U << DMA_SxCR_CHSEL_Pos) | DMA_SxCR_PL_1 | DMA_SxCR_MSIZE_1 | DMA_SxCR_PSIZE_1 |
      DMA_SxCR_MINC | DMA_SxCR_CIRC | DMA_SxCR_HTIE | DMA_SxCR_TCIE | DMA_SxCR_TEIE | DMA_SxCR_DMEIE;
  HAL_NVIC_SetPriority(DMA2_Stream0_IRQn, 6, 0);   /* numerically >= configMAX_SYSCALL (5) */
  HAL_NVIC_EnableIRQ(DMA2_Stream0_IRQn);
  DMA2_Stream0->CR |= DMA_SxCR_EN;

#if ACQ_FAST
  TIM8->CR1 = 0U;
  TIM8->PSC = 0U;
  TIM8->RCR = 0U;
  TIM8->ARR = TIM8_ARR;
  TIM8->CR2 = TIM_CR2_MMS_1;     /* update event -> TRGO */
  TIM8->EGR = TIM_EGR_UG;
  TIM8->SR = 0U;
  TIM8->CR1 = TIM_CR1_ARPE | TIM_CR1_CEN;   /* ARR preloaded: frequency tracking changes it glitch-free */
  windowFs = (float)TIM8_HZ / (float)(TIM8_ARR + 1U) / (float)ACQ_DECIM;
#else
  TIM3->CR1 = 0U;
  TIM3->PSC = 0U;
  TIM3->ARR = TIM3_ARR;
  TIM3->CR2 = TIM_CR2_MMS_1;     /* update event -> TRGO */
  TIM3->EGR = TIM_EGR_UG;
  TIM3->SR = 0U;
  TIM3->CR1 = TIM_CR1_ARPE | TIM_CR1_CEN;   /* ARR preloaded: frequency tracking changes it glitch-free */
  windowFs = (float)SAMPLE_HZ;
#endif
}

#if ACQ_FAST
/* Average every ACQ_DECIM fast sequences of one DMA half into one 6.4 kHz sample in buf.
 * Packed words (ADC2 << 16 | ADC1) are summed in two groups of 10 (10 x 4095 fits 16 bits,
 * no carry between the halves). Rails are checked on every fast sample with the Cortex-M4
 * saturating SIMD subtract (non-zero half = above HIGH or below LOW), so OUT_OF_RANGE keeps
 * its 0.9.x meaning; rank 5 checks only the CT half. Returns true when a 64-sample half of
 * buf is complete. Built with -O2 even in the -O0 Debug build: it runs 800 times per second.
 * The half being read is not the one the DMA is writing, so plain reads are safe. */
#define RAIL_HI  ((uint32_t)ADC_HIGH_RAIL - 1U) * 0x00010001U   /* > 4086: high rail */
#define RAIL_LO  ((uint32_t)ADC_LOW_RAIL + 1U) * 0x00010001U    /* < 9: low rail */
#define SURGE_PRE (SURGE_PRE_COUNTS * 0x00010001U)              /* P or N far from mid-scale */
#define SUM10(sfx)   for (unsigned int s = 0; s < ACQ_DECIM / 2U; s++, q += RANKS) {     uint32_t w0 = q[0], w1 = q[1], w2 = q[2], w3 = q[3], w4 = q[4];     s0##sfx += w0; s1##sfx += w1; s2##sfx += w2; s3##sfx += w3; s4##sfx += w4;     r0 |= __UQSUB16(w0, RAIL_HI) | __UQSUB16(RAIL_LO, w0);     r1 |= __UQSUB16(w1, RAIL_HI) | __UQSUB16(RAIL_LO, w1);     r2 |= __UQSUB16(w2, RAIL_HI) | __UQSUB16(RAIL_LO, w2);     r3 |= __UQSUB16(w3, RAIL_HI) | __UQSUB16(RAIL_LO, w3);     r4 |= __UQSUB16(w4, RAIL_HI) | __UQSUB16(RAIL_LO, w4);     pre |= __UQSUB16(w0, SURGE_PRE) | __UQSUB16(w1, SURGE_PRE) | __UQSUB16(w2, SURGE_PRE) | __UQSUB16(w3, SURGE_PRE);   }
static void surgePush(uint8_t extraFlags)
{
  uint32_t h = surgeQHead;
  if (h - surgeQTail >= SURGE_Q) { surgeQLost++; return; }
  surgeQ[h % SURGE_Q] = det;
  surgeQ[h % SURGE_Q].flags |= extraFlags;
  surgeQHead = h + 1U;
}

/* Surge detector, one DMA half (FAST_HALF_SEQ sequences). The exact per-sample pass runs only
 * when some P or N was far from mid-scale (pre) or an event is open; otherwise the half is
 * known to be below threshold. docs/surge-detection-design.md section 3. */
__attribute__((optimize("O2")))
static void surgeHalf(const uint32_t *q, bool pre, bool ctRail)
{
  uint32_t base = fastSeq, en = surgeEnMask;
  fastSeq = base + FAST_HALF_SEQ;
  if (en == 0U) { detActive = false; detQuiet = false; ctRun = 0U; return; }
  int32_t th = SURGE_TH_COUNTS;
  bool test = surgeTestHalves != 0U && !detQuiet && (!detActive || (det.flags & SURGE_RAW_TEST));
  if (test) { th = SURGE_TEST_COUNTS; surgeTestHalves--; pre = true; }
  if (pre || detActive || detQuiet) {
    for (unsigned int i = 0; i < FAST_HALF_SEQ; i++, q += RANKS) {
      uint32_t seq = base + i, m = 0U;
      for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) {
        uint32_t w = q[ch];
        int32_t d = (int32_t)(w & 0xFFFFU) - (int32_t)(w >> 16);
        int32_t a = d < 0 ? -d : d;
        if (a < th || !(en & (1U << ch))) { detRun[ch] = 0U; continue; }
        m |= 1U << ch;
        if (detQuiet) continue;
        if (!detActive) {
          memset(&det, 0, sizeof(det));
          det.start_seq = seq;
          detActive = true;
          if (test) det.flags |= SURGE_RAW_TEST;
        }
        if (!(det.mask_all & (1U << ch)) && d < 0) det.negative |= (uint8_t)(1U << ch);
        det.mask_all |= (uint8_t)(1U << ch);
        if (seq - det.start_seq <= 1U) det.mask_first |= (uint8_t)(1U << ch);
        if ((uint32_t)a > det.peak[ch]) det.peak[ch] = (uint16_t)a;
        if (det.over[ch] < 0xFFFFU) det.over[ch]++;
        if (a >= SURGE_CLIP_COUNTS && det.clip[ch] < 0xFFFFU) det.clip[ch]++;
        if (++detRun[ch] > SURGE_STUCK_SEQ) det.flags |= SURGE_RAW_STUCK;
      }
      if (m) { detLastOver = seq; if (detActive) det.end_seq = seq; }
    }
  }
  uint32_t end = base + FAST_HALF_SEQ;
  if (detActive) {
    if (ctRail) det.flags |= SURGE_RAW_CT;
    if (end - detLastOver >= SURGE_HOLD_SEQ) { surgePush(0U); detActive = false; }
    else if (end - det.start_seq >= SURGE_MAX_SEQ) { surgePush(SURGE_RAW_FORCED); detActive = false; detQuiet = true; }
  } else if (detQuiet && end - detLastOver >= SURGE_HOLD_SEQ) detQuiet = false;
  /* CT-only spike: CT at a rail for one half (<= 1.25 ms) with no voltage event. Longer runs
   * (inrush of a load) are ignored. */
  if (ctRail) { if (ctRun < 255U) ctRun++; }
  else {
    if (ctRun == 1U && !detActive && !detQuiet) {
      memset(&det, 0, sizeof(det));
      det.start_seq = det.end_seq = end - FAST_HALF_SEQ;
      surgePush(SURGE_RAW_CT_ONLY | SURGE_RAW_CT);
    }
    ctRun = 0U;
  }
}

static inline uint32_t avgPacked(uint32_t x, uint32_t y)
{
  uint32_t lo = (x & 0xFFFFU) + (y & 0xFFFFU), hi = (x >> 16) + (y >> 16);
  return (((hi + ACQ_DECIM / 2U) / ACQ_DECIM) << 16) | ((lo + ACQ_DECIM / 2U) / ACQ_DECIM);
}
__attribute__((optimize("O2")))
static bool decimate(const volatile uint32_t *p)
{
  const uint32_t *q = (const uint32_t *)p;
  bool halfDone = false;
  uint32_t r0 = 0U, r1 = 0U, r2 = 0U, r3 = 0U, r4 = 0U, pre = 0U;
  for (unsigned int g = 0; g < FAST_HALF_SEQ / ACQ_DECIM; g++) {
    uint32_t s0a = 0U, s1a = 0U, s2a = 0U, s3a = 0U, s4a = 0U;
    uint32_t s0b = 0U, s1b = 0U, s2b = 0U, s3b = 0U, s4b = 0U;
    SUM10(a)
    SUM10(b)
    volatile uint32_t *o = &buf[slowPos * RANKS];
    o[0] = avgPacked(s0a, s0b); o[1] = avgPacked(s1a, s1b); o[2] = avgPacked(s2a, s2b);
    o[3] = avgPacked(s3a, s3b); o[4] = avgPacked(s4a, s4b);
    if (++slowPos == HALF_SAMPLES) halfDone = true;
    else if (slowPos == 2U * HALF_SAMPLES) { slowPos = 0U; halfDone = true; }
  }
  railBits |= (r0 ? 1U : 0U) | (r1 ? 2U : 0U) | (r2 ? 4U : 0U) | (r3 ? 8U : 0U) | ((r4 & 0xFFFFU) ? 16U : 0U);
  surgeHalf((const uint32_t *)p, pre != 0U, (r4 & 0xFFFFU) != 0U);
  return halfDone;
}
#endif

void DMA2_Stream0_IRQHandler(void)
{
  uint32_t isr = DMA2->LISR;
  DMA2->LIFCR = isr & (DMA_LISR_FEIF0 | DMA_LISR_DMEIF0 | DMA_LISR_TEIF0 | DMA_LISR_HTIF0 | DMA_LISR_TCIF0);
  if (isr & (DMA_LISR_TEIF0 | DMA_LISR_DMEIF0)) dmaError = true;
#if ACQ_FAST
  uint32_t t0 = DWT->CYCCNT;
  bool ht = (isr & DMA_LISR_HTIF0) != 0U, tc = (isr & DMA_LISR_TCIF0) != 0U;
  bool notify = false;
  if (ht && tc) dmaError = true;            /* this interrupt was late: a fast half was lost, resync */
  else if (ht || tc) {
    if (decimate(&fastBuf[(tc ? 1U : 0U) * FAST_HALF_SEQ * RANKS])) { halvesDone++; notify = true; }
  }
  uint32_t dt = DWT->CYCCNT - t0;
  isrCycSum += dt;
  isrCalls++;
  if (dt > isrCycMax) isrCycMax = dt;
  if (!notify && !dmaError) return;
#else
  if (isr & DMA_LISR_HTIF0) halvesDone++;
  if (isr & DMA_LISR_TCIF0) halvesDone++;
#endif
  BaseType_t woken = pdFALSE;
  if (task != NULL) vTaskNotifyGiveFromISR(task, &woken);
  portYIELD_FROM_ISR(woken);
}

#if ACQ_FAST
/* VBAT on ADC3, software-started (ADC3 is independent of the ADC1/ADC2 dual mode).
 * n conversions of 23.4 us each; bounded wait. Returns the sum, 0 if the ADC does not answer. */
static uint32_t vbatRead(uint32_t n)
{
  uint32_t sum = 0U;
  for (uint32_t i = 0; i < n; i++) {
    ADC3->SR = 0U;
    ADC3->CR2 |= ADC_CR2_SWSTART;
    unsigned int k = 0;
    while (!(ADC3->SR & ADC_SR_EOC) && k < 20000U) k++;
    if (k >= 20000U) return 0U;
    sum += ADC3->DR & 0xFFFU;
  }
  return sum;
}
#define VBAT_READS 16U
#endif

/* ---- processing ---------------------------------------------------------- */

/* base: absolute index (since hwStart) of the first sample of this half. */
static void accumulate(unsigned int half, uint32_t base, bool contiguous)
{
  const volatile uint32_t *p = &buf[half * HALF_SAMPLES * RANKS];
#if ACQ_FAST
  taskENTER_CRITICAL();
  uint32_t rb = railBits;
  railBits = 0U;
  taskEXIT_CRITICAL();
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) if (rb & (1U << ch)) win.rail[ch] = true;
  if (rb & (1U << 4)) win.ctRail = true;
#endif
  for (unsigned int s = 0; s < HALF_SAMPLES; s++, p += RANKS) {
    int32_t dv[ACQ_AC_CHANNELS];
    for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) {
      uint32_t w = p[ch];
      uint16_t pv = (uint16_t)(w & 0xFFFFU), nv = (uint16_t)(w >> 16);
      int32_t d = (int32_t)pv - (int32_t)nv;
      dv[ch] = d;
      win.sum[ch] += d;
      win.sumsq[ch] += (uint64_t)((int64_t)d * d);
      if (pv <= ADC_LOW_RAIL || pv >= ADC_HIGH_RAIL || nv <= ADC_LOW_RAIL || nv >= ADC_HIGH_RAIL) win.rail[ch] = true;
    }
    uint32_t w = p[4];
    uint16_t ct = (uint16_t)(w & 0xFFFFU), vb = (uint16_t)(w >> 16);
    Pq_Sample(dv, (int32_t)ct, base + s);
    unsigned int ph = (base + s) & 127U;
    wfV[ph] = (int16_t)(pqNext.ref_line >= 0 ? dv[pqNext.ref_line] : 0);
    wfI[ph] = (int16_t)ct;
    win.ctSum += ct;
    win.ctSumsq += (uint64_t)ct * ct;
    if (ct <= ADC_LOW_RAIL || ct >= ADC_HIGH_RAIL) win.ctRail = true;
    win.vbatSum += vb;
  }
  win.count += HALF_SAMPLES;
  win.halves++;
  Pq_HalfDone(contiguous, (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));
}

static float rmsCounts(int64_t sum, uint64_t sumsq, uint32_t n)
{
  float mean = (float)sum / (float)n;
  float var = (float)sumsq / (float)n - mean * mean;
  return var > 0.0f ? sqrtf(var) : 0.0f;
}

static GPIO_TypeDef *const diagPort[ACQ_AC_CHANNELS] = { DIAG_S1_GPIO_Port, DIAG_S2_GPIO_Port, DIAG_S3_GPIO_Port, DIAG_S4_GPIO_Port };
static const uint16_t diagPin[ACQ_AC_CHANNELS] = { DIAG_S1_Pin, DIAG_S2_Pin, DIAG_S3_Pin, DIAG_S4_Pin };
#define DIAG_ALL_PINS ((uint32_t)(DIAG_S1_Pin | DIAG_S2_Pin | DIAG_S3_Pin | DIAG_S4_Pin))

static uint8_t readDiagRaw(void)
{
  uint8_t m = 0U;
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++)
    if (HAL_GPIO_ReadPin(diagPort[ch], diagPin[ch]) == GPIO_PIN_SET) m |= (uint8_t)(1U << ch);
  return m;
}

/* DIAG debounce (0.13.2): the pin is open drain with a pull-up, a bad joint or noise can pull it
 * low for a moment. Task, every 10 ms half. */
#define DIAG_FAIL_POLLS 3U
#define DIAG_OK_POLLS   10U
#define DIAG_EXTI_BURST 16U     /* edges in one 10 ms poll before the EXTI lines are masked until the next */
static volatile uint8_t diagOk = 0x0FU;   /* debounced, bit = OK */
static bool diagInit;
static uint8_t diagRun[ACQ_AC_CHANNELS];  /* polls in a row that disagree with diagOk */
static uint32_t diagGlitch[ACQ_AC_CHANNELS] __attribute__((section(".ccmbss")));
static volatile uint32_t diagEdges[ACQ_AC_CHANNELS] __attribute__((section(".ccmbss")));
static volatile uint8_t diagBurst;

static void diagService(void)
{
  uint8_t raw = readDiagRaw(), ok = diagOk;
  if (!diagInit) { diagInit = true; diagOk = raw; return; }
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) {
    uint8_t bit = (uint8_t)(1U << ch);
    if ((raw & bit) == (ok & bit)) {
      if ((ok & bit) && diagRun[ch] > 0U) diagGlitch[ch]++;   /* short low that did not confirm */
      diagRun[ch] = 0U;
      continue;
    }
    if (++diagRun[ch] >= ((ok & bit) ? DIAG_FAIL_POLLS : DIAG_OK_POLLS)) { ok ^= bit; diagRun[ch] = 0U; }
  }
  diagOk = ok;
  diagBurst = 0U;
  EXTI->IMR |= DIAG_ALL_PINS;               /* unmask after a burst */
}

static bool readDiag(unsigned int ch) { return (diagOk & (1U << ch)) != 0U; }

/* EXTI falling edge on a DIAG pin (configured in MX_GPIO_Init; the other pins on these EXTI lines
 * are not handled anywhere). Counting only; a burst masks the lines until the next poll. */
void HAL_GPIO_EXTI_Callback(uint16_t GPIO_Pin)
{
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) {
    if (GPIO_Pin != diagPin[ch]) continue;
    diagEdges[ch]++;
    if (++diagBurst >= DIAG_EXTI_BURST) EXTI->IMR &= ~DIAG_ALL_PINS;
  }
}

/* nextIdx: absolute index of the first sample of the next window. */
static TickType_t railOnSince;
static bool railWasOn;

#if ACQ_FAST
/* 0.13.2 false-surge filter: every voltage record waits here 1 s (or until 8 are waiting) before
 * surge.c classifies it, so the decision can look after the event too:
 *  - mains edge: the supply was below 50 % from 1 s before the event to now (breaker, fan back-EMF)
 *  - repeat: 8 or more events in a row on the same line at multiples of 10 ms (+-1.5 ms, up to
 *    60 ms) = a measurement fault; multi-stroke lightning is irregular and shorter. */
#define HOLD_N       8U
#define HOLD_MS      1000U
#define EDGE_WIN_MS  1000U
#define TRAIN_MIN    8U
static SurgeRaw hold[HOLD_N] __attribute__((section(".ccmbss")));
static uint32_t holdHead, holdTail;
static uint32_t trainLast[ACQ_AC_CHANNELS];
static uint8_t trainRun[ACQ_AC_CHANNELS], trainHas;

static bool periodic(uint32_t dSeq, float fastHz)
{
  float ms = (float)dSeq * 1000.0f / fastHz;
  int k = (int)(ms / 10.0f + 0.5f);
  return k >= 1 && k <= 6 && fabsf(ms - 10.0f * (float)k) <= 1.5f;
}

static unsigned int firstLine(const SurgeRaw *r)
{
  uint8_t m = r->mask_first ? r->mask_first : r->mask_all;
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) if (m & (1U << ch)) return ch;
  return ACQ_AC_CHANNELS;
}

static void processHeld(uint32_t seqNow, float fastHz, uint32_t nowMs)
{
  const SurgeRaw *r = &hold[holdTail % HOLD_N];
  uint8_t hint = 0U;
  unsigned int b = firstLine(r);
  if (b < ACQ_AC_CHANNELS) {
    uint8_t run = 1U;
    if ((trainHas & (1U << b)) && periodic(r->start_seq - trainLast[b], fastHz)) run = trainRun[b] < 255U ? (uint8_t)(trainRun[b] + 1U) : 255U;
    unsigned int total = run;
    uint32_t prev = r->start_seq;
    for (uint32_t i = holdTail + 1U; i != holdHead; i++) {           /* the ones waiting behind it */
      const SurgeRaw *q = &hold[i % HOLD_N];
      if (firstLine(q) != b) continue;
      if (!periodic(q->start_seq - prev, fastHz)) break;
      prev = q->start_seq;
      total++;
    }
    trainLast[b] = r->start_seq; trainRun[b] = run; trainHas |= (uint8_t)(1U << b);
    if (total >= TRAIN_MIN) hint |= SURGE_HINT_REPEAT;
  }
  uint32_t ageMs = (uint32_t)((float)(seqNow - r->start_seq) * 1000.0f / fastHz);
  if (Pq_LowSince(nowMs - ageMs - EDGE_WIN_MS)) hint |= SURGE_HINT_EDGE;
  Surge_Process(r, seqNow, fastHz, hint);
  holdTail++;
}

/* Task side of the surge detector, once per 10 ms half: which lines to watch (AMC fitted,
 * rail on and settled, DIAG high: design 3.1) and hand the interrupt's records to surge.c. */
static void surgeService(void)
{
  TickType_t now = xTaskGetTickCount();
  bool railOn = (En_3v3_AMC_GPIO_Port->ODR & En_3v3_AMC_Pin) != 0U;
  if (railOn && !railWasOn) railOnSince = now;
  railWasOn = railOn;
  uint8_t en = 0U;
  if (amcFitted && railOn && now - railOnSince >= pdMS_TO_TICKS(RAIL_SETTLE_MS))
    for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) if (readDiag(ch)) en |= (uint8_t)(1U << ch);
  uint8_t enabled = Control_EnabledMask();
  en &= enabled;                           /* 0.14.0: disabled channels are never watched */
  surgeEnMask = en;
  float fastHz = windowFs * (float)ACQ_DECIM;
  /* A CT-only spike is held 300 ms and dropped if the supply dipped from 1 s before it to then:
   * cutting or restoring the AC (fan inrush, contact arcing) puts the CT on a rail. */
  static SurgeRaw ctPend;
  static uint32_t ctPendMs;
  static bool ctPendHas;
  uint32_t nowMs = (uint32_t)(now * portTICK_PERIOD_MS);
  while (surgeQTail != surgeQHead) {
    SurgeRaw r = surgeQ[surgeQTail % SURGE_Q];
    surgeQTail++;
    /* a line disabled after the interrupt recorded it: drop its part (0.14.0) */
    if (!(r.flags & SURGE_RAW_CT_ONLY)) {
      r.mask_first &= enabled; r.mask_all &= enabled;
      if (r.mask_all == 0U) continue;
    }
    /* a CT spike right after a relay write is switching, whatever the supply did */
    if ((r.flags & SURGE_RAW_CT_ONLY) && !Surge_InSwitchWindow(nowMs - 10U)) {
      if (!ctPendHas) { ctPend = r; ctPendMs = nowMs; ctPendHas = true; }
      continue;
    }

    /* DIAG of the event lines now (the AMC may flag an overload right after a real surge) */
    uint8_t m = r.mask_first ? r.mask_first : r.mask_all;
    if ((readDiagRaw() & m) != m) r.flags |= SURGE_RAW_DIAG;
    if (holdHead - holdTail >= HOLD_N) processHeld(fastSeq, fastHz, nowMs);   /* full: oldest goes early */
    hold[holdHead % HOLD_N] = r;
    holdHead++;
  }
  while (holdHead != holdTail &&
         (float)(fastSeq - hold[holdTail % HOLD_N].start_seq) * 1000.0f / fastHz >= (float)HOLD_MS)
    processHeld(fastSeq, fastHz, nowMs);
  if (ctPendHas && nowMs - ctPendMs >= 300U) {
    ctPendHas = false;
    if (Pq_DipSince(ctPendMs - 1000U)) Surge_NoteCtDip();
    else Surge_Process(&ctPend, fastSeq, fastHz, 0U);
  }
  uint32_t lost = surgeQLost;
  if (lost) { taskENTER_CRITICAL(); surgeQLost -= lost; taskEXIT_CRITICAL(); Surge_NoteLost(lost); }
}
#endif

static void finishWindow(uint32_t nextIdx)
{
  TickType_t now = xTaskGetTickCount();
  uint32_t n = win.count;
  AcqSnapshot s;
  taskENTER_CRITICAL();
  s = snap;
  taskEXIT_CRITICAL();

  bool railOn = (En_3v3_AMC_GPIO_Port->ODR & En_3v3_AMC_Pin) != 0U;
  if (railOn && !railWasOn) railOnSince = now;
  railWasOn = railOn;

  uint8_t enabled = Control_EnabledMask();
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) {
    AcqSignal *a = &s.ac_v[ch];
    float rms = rmsCounts(win.sum[ch], win.sumsq[ch], n);
    s.diag[ch] = readDiag(ch) ? 1U : 0U;
    a->raw = (uint16_t)(rms + 0.5f);
    a->value = (int32_t)(rms * AC_SCALE_X10 + 0.5f);
    if (!(enabled & (1U << ch))) {
      /* 0.14.0: the ADC still scans this channel, its data is ignored (relay/AMC3330 not fitted) */
      a->validity = ACQ_DISABLED; a->value = 0; a->raw = 0U; s.diag[ch] = 1U;
    }
    else if (!amcFitted) a->validity = ACQ_NOT_FITTED;
    else if (!railOn) a->validity = ACQ_RAIL_OFF;
    else if (now - railOnSince < pdMS_TO_TICKS(RAIL_SETTLE_MS)) a->validity = ACQ_NO_DATA;
    else if (!s.diag[ch] || win.sum[ch] / (int32_t)n < FAILSAFE_COUNTS) a->validity = ACQ_DIAG_FAIL;
    else if (win.rail[ch]) a->validity = ACQ_OUT_OF_RANGE;
    else a->validity = ACQ_VALID;
    snapTick[ch] = now;
  }

  float ctRms = rmsCounts((int64_t)win.ctSum, win.ctSumsq, n);
  s.ct.raw = (uint16_t)((win.ctSum + n / 2U) / n);
  s.ct.value = (int32_t)(ctRms * CT_MA_PER_COUNT + 0.5f);
  if (s.ct.value < (int32_t)PQ_CT_NOISE_MA) s.ct.value = 0;   /* noise floor (~12 mA), 0.13.2 */
  s.ct.validity = win.ctRail ? ACQ_OUT_OF_RANGE : ACQ_VALID;
  snapTick[ACQ_AC_CHANNELS] = now;

  /* Same formula as the bring-up estimate: 3000 mV x (49.9k + 49.9k + 56k) / 56k / 4095. */
#if ACQ_FAST
  uint32_t vbSum = vbatRead(VBAT_READS), vbN = VBAT_READS;
#else
  uint32_t vbSum = win.vbatSum, vbN = n;
#endif
  s.vbat.raw = (uint16_t)((vbSum + vbN / 2U) / vbN);
  s.vbat.value = (int32_t)(((uint64_t)vbSum * 3000U * 1558U + (uint64_t)vbN * 4095U * 560U / 2U) /
      ((uint64_t)vbN * 4095U * 560U));
  s.vbat.validity = (s.vbat.raw <= ADC_LOW_RAIL || s.vbat.raw >= ADC_HIGH_RAIL) ? ACQ_OUT_OF_RANGE : ACQ_VALID;
  snapTick[ACQ_AC_CHANNELS + 1U] = now;

  /* power quality for this window, then the setup of the next one */
  int32_t lineDv[ACQ_AC_CHANNELS];
  float lineRms[ACQ_AC_CHANNELS];
  int ref = -1;
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) {
    lineRms[ch] = rmsCounts(win.sum[ch], win.sumsq[ch], n);
    lineDv[ch] = s.ac_v[ch].validity == ACQ_VALID ? s.ac_v[ch].value : -1;
  }
  int curRef = pqNext.ref_line;
  {
    /* waveform of this window's last cycle, DC removed with this window's means */
    float dcv = curRef >= 0 ? (float)win.sum[curRef] / (float)n : 0.0f, dci = (float)win.ctSum / (float)n;
    static int16_t v[128], i[128];
    for (unsigned int k = 0; k < 128U; k++) {
      v[k] = curRef >= 0 ? (int16_t)lroundf((float)wfV[k] - dcv) : 0;
      i[k] = (int16_t)lroundf((float)wfI[k] - dci);
    }
    taskENTER_CRITICAL();
    memcpy(wfPub.v, v, sizeof(v));
    memcpy(wfPub.i, i, sizeof(i));
    wfPub.ref_line = (int8_t)curRef;
    wfPub.fs = windowFs;
    wfPub.v_per_count = VOLT_PER_COUNT * 200.1f;
    wfPub.a_per_count = CT_MA_PER_COUNT / 1000.0f;
    wfPub.seq++;
    taskEXIT_CRITICAL();
  }
  Pq_EndWindow(n, windowFs, curRef >= 0 ? lineRms[curRef] : 0.0f, ctRms, s.ct.validity == ACQ_VALID, lineDv, &s.pq);
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) {
    pqNext.line_valid[ch] = lineDv[ch] >= 0;
    pqNext.dc_v[ch] = (float)win.sum[ch] / (float)n;
    if (ref < 0 && lineDv[ch] > 500) ref = (int)ch;      /* first VALID (so enabled) line above 50 V */
  }
  pqNext.ref_line = ref;
  pqNext.dc_i = (float)win.ctSum / (float)n;
  pqNext.start_idx = nextIdx;
  Pq_BeginWindow(&pqNext);
#if ACQ_FAST
  uint32_t arr = Pq_NextArr(TIM8_ARR, TIM8_HZ / ACQ_DECIM);
  TIM8->ARR = arr;                                       /* takes effect at the next update */
  windowFs = (float)TIM8_HZ / (float)(arr + 1U) / (float)ACQ_DECIM;
  {
    /* DMA interrupt cost, logged once a minute while S1 is on the bench */
    static uint32_t logWindows;
    if (++logWindows >= 60U) {
      logWindows = 0U;
      taskENTER_CRITICAL();
      uint32_t mx = isrCycMax, sum = isrCycSum, calls = isrCalls;
      isrCycMax = 0U; isrCycSum = 0U; isrCalls = 0U;
      taskEXIT_CRITICAL();
      uint32_t avg = calls ? sum / calls : 0U;
      /* load %% x100 = avg cycles x calls per second / core clock */
      uint32_t loadX100 = (uint32_t)((uint64_t)sum * 100U * 100U / ((uint64_t)SystemCoreClock * 60U));
      (void)DebugLog_Printf("ACQ: fast isr avg %lu max %lu cyc, %lu calls/min, load %lu.%02lu %%, fs %lu mHz\r\n",
          (unsigned long)avg, (unsigned long)mx, (unsigned long)calls,
          (unsigned long)(loadX100 / 100U), (unsigned long)(loadX100 % 100U), (unsigned long)(windowFs * 1000.0f));
    }
  }
#else
  uint32_t arr = Pq_NextArr(TIM3_ARR, 84000000U);
  TIM3->ARR = arr;                                       /* takes effect at the next update */
  windowFs = 84000000.0f / (float)(arr + 1U);
#endif

#if ACQ_FAST
  Surge_Second(surgeEnMask != 0U, surgeEnMask);
#endif
  s.cal_version = 0U;
  taskENTER_CRITICAL();
  snap.ac_v[0] = s.ac_v[0]; snap.ac_v[1] = s.ac_v[1]; snap.ac_v[2] = s.ac_v[2]; snap.ac_v[3] = s.ac_v[3];
  snap.ct = s.ct;
  snap.vbat = s.vbat;
  memcpy(snap.diag, s.diag, sizeof(snap.diag));
  snap.cal_version = s.cal_version;
  snap.pq = s.pq;
  taskEXIT_CRITICAL();
  History_AddSecond(&s);
  if (++windowsSinceCheckpoint >= ENERGY_CHECKPOINT_WINDOWS) {
    windowsSinceCheckpoint = 0U;
    Storage_CheckpointEnergy(s.pq.energy_uwh);
  }
  memset(&win, 0, sizeof(win));
}

static void setRunning(bool running, bool restarted, uint32_t missed, bool cycleDone)
{
  taskENTER_CRITICAL();
  snap.running = running;
  if (restarted) snap.restarts++;
  snap.missed_halves += missed;
  if (cycleDone) snap.cycles++;
  taskEXIT_CRITICAL();
}

static void acquisitionTask(void *arg)
{
  (void)arg;
  uint32_t consumed = 0U;
  bool gap = true;                      /* next half does not follow the previous one */
  TickType_t lastRestart = xTaskGetTickCount();
  Pq_Init();
  Pq_SetEnergy(Storage_RestoredEnergy());
  pqNext.ref_line = -1;
  pqNext.dc_i = 2048.0f;
  Pq_BeginWindow(&pqNext);
  hwStart();
  setRunning(true, false, 0U, false);

  for (;;) {
    bool got = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(STALL_MS)) != 0U;
    Supervisor_TaskHeartbeat(SUP_TASK_ACQ);   /* task alive; data health is in the snapshot */
    bool adcOverrun = (ADC123_COMMON->CSR & (ADC_CSR_OVR1 | ADC_CSR_OVR2)) != 0U;
    if (!got || dmaError || adcOverrun) {
      setRunning(false, false, 0U, false);
      TickType_t now = xTaskGetTickCount();
      if (now - lastRestart < pdMS_TO_TICKS(RESTART_GAP_MS)) continue;   /* bounded restarts */
      (void)DebugLog_Printf("ACQ: restart (%s)\r\n", !got ? "stall" : dmaError ? "DMA error" : "ADC overrun");
      lastRestart = now;
      memset(&win, 0, sizeof(win));
      consumed = 0U;
      hwStart();
      pqNext.start_idx = 0U;
      Pq_BeginWindow(&pqNext);
      gap = true;
      setRunning(true, true, 0U, false);
      continue;
    }
    uint32_t done = halvesDone;
    uint32_t pending = done - consumed;
    if (pending == 0U) continue;
    uint32_t missed = pending - 1U;     /* older halves were already overwritten */
    consumed = done;
    accumulate((done - 1U) & 1U, (done - 1U) * HALF_SAMPLES, missed == 0U && !gap);   /* HT: half 0, TC: half 1 */
    diagService();
#if ACQ_FAST
    surgeService();
#endif
    gap = false;
    bool cycleDone = (win.halves % 2U) == 0U;
    setRunning(true, false, missed, cycleDone);
    if (win.halves >= HALVES_PER_WINDOW) finishWindow(done * HALF_SAMPLES);
  }
}

/* ---- API ----------------------------------------------------------------- */

/* Bench self-test of the whole surge path (serial SURGETEST): for 25 ms (20 DMA halves) the
 * detector threshold is 315 V, so the next 230 V sine peak on every watched line makes one
 * event, flagged as a test and never counted. */
bool Acquisition_SurgeSelfTest(void)
{
#if ACQ_FAST
  if (surgeEnMask == 0U) return false;
  surgeTestHalves = 20U;
  return true;
#else
  return false;
#endif
}

bool Acquisition_Start(void)
{
  if (task != NULL) return true;
  memset(&snap, 0, sizeof(snap));
  memset(diagGlitch, 0, sizeof(diagGlitch));       /* .ccmbss is not zeroed at reset */
  memset((void *)diagEdges, 0, sizeof(diagEdges));
  StConfig cfg;
  Storage_GetConfig(&cfg);
  if (cfg.amc_fitted != 0xFFU) amcFitted = cfg.amc_fitted != 0U;
  ctPhaseDeg = (float)cfg.ct_phase_cdeg / 100.0f;
  if (cfg.ct_phase_cdeg == 0) ctPhaseDeg = ACQ_CT_PHASE_DEG;
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++)
    snap.ac_v[ch].validity = !(Control_EnabledMask() & (1U << ch)) ? ACQ_DISABLED : amcFitted ? ACQ_NO_DATA : ACQ_NOT_FITTED;
  /* Below Control (AboveNormal), above the default task and HTTP connections. */
  task = xTaskCreateStatic(acquisitionTask, "acq", sizeof(stack) / sizeof(stack[0]), NULL,
      osPriorityNormal1, stack, &tcb);
  if (task != NULL)
    (void)DebugLog_Printf("ACQ: dual ADC %u Hz (x%u fast), AMC3330 %s\r\n", SAMPLE_HZ, ACQ_DECIM, amcFitted ? "fitted" : "not fitted");
  return task != NULL;
}

static void age(AcqSignal *s, TickType_t at, TickType_t now)
{
  if (s->validity == ACQ_NO_DATA || s->validity == ACQ_NOT_FITTED || s->validity == ACQ_DISABLED) { s->age_ms = 0U; return; }
  s->age_ms = (uint32_t)((now - at) * portTICK_PERIOD_MS);
  if (s->age_ms > STALE_MS) s->validity = ACQ_STALE;
}

void Acquisition_GetSnapshot(AcqSnapshot *out)
{
  if (out == NULL) return;
  TickType_t t[ACQ_AC_CHANNELS + 2U];
  taskENTER_CRITICAL();
  *out = snap;
  memcpy(t, snapTick, sizeof(t));
  taskEXIT_CRITICAL();
  TickType_t now = xTaskGetTickCount();
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) age(&out->ac_v[ch], t[ch], now);
  age(&out->ct, t[ACQ_AC_CHANNELS], now);
  age(&out->vbat, t[ACQ_AC_CHANNELS + 1U], now);
}

bool Acquisition_AmcFitted(void) { return amcFitted; }

uint8_t Acquisition_DiagMask(void) { return (uint8_t)(diagOk | (~Control_EnabledMask() & 0x0FU)); }

void Acquisition_DiagCounts(uint32_t glitch[ACQ_AC_CHANNELS], uint32_t edges[ACQ_AC_CHANNELS])
{
  taskENTER_CRITICAL();
  for (unsigned int ch = 0; ch < ACQ_AC_CHANNELS; ch++) { glitch[ch] = diagGlitch[ch]; edges[ch] = diagEdges[ch]; }
  taskEXIT_CRITICAL();
}
uint64_t Acquisition_EnergyUwh(void)
{
  taskENTER_CRITICAL();
  uint64_t e = snap.pq.energy_uwh;
  taskEXIT_CRITICAL();
  return e;
}
float Acquisition_CtPhaseDeg(void) { return ctPhaseDeg; }

void Acquisition_GetWaveform(AcqWaveform *out)
{
  if (out == NULL) return;
  taskENTER_CRITICAL();
  *out = wfPub;
  taskEXIT_CRITICAL();
}

const char *Acquisition_EventName(AcqPqEvent e)
{
  switch (e) {
    case PQ_EV_SAG: return "SAG";
    case PQ_EV_SWELL: return "SWELL";
    case PQ_EV_INTERRUPTION: return "INTERRUPTION";
    default: return "NONE";
  }
}

const char *Acquisition_ContactName(AcqPqContact c)
{
  switch (c) {
    case PQ_CONTACT_OK: return "OK";
    case PQ_CONTACT_NO_VOLTAGE: return "NO_VOLTAGE";
    case PQ_CONTACT_STUCK_ON: return "STUCK_ON";
    default: return "UNKNOWN";
  }
}

const char *Acquisition_ValidityName(AcqValidity v)
{
  switch (v) {
    case ACQ_VALID: return "VALID";
    case ACQ_STALE: return "STALE";
    case ACQ_OUT_OF_RANGE: return "OUT_OF_RANGE";
    case ACQ_DIAG_FAIL: return "DIAG_FAIL";
    case ACQ_RAIL_OFF: return "RAIL_OFF";
    case ACQ_NOT_FITTED: return "NOT_FITTED";
    case ACQ_DISABLED: return "DISABLED";
    default: return "NO_DATA";
  }
}
