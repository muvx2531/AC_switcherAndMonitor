#include "surge.h"
#include "boot.h"
#include "control.h"
#include "debug_log.h"
#include "main.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

/* Classification, counters and MOV wear (docs/surge-detection-design.md sections 4, 5, 5.1, 5.2).
 * Runs in the Acquisition task (Surge_Process, Surge_Second); readers copy under a critical
 * section. Control calls Surge_NoteSwitch from its own task. */

#define SWITCH_WINDOW_MS 50U
#define L4_T_OVER_US     50U          /* D2: clip and t_over >= 50 us = level 4 */
#define WEAR_WARN_PPM    500000U      /* 50 % */
#define WEAR_REPLACE_PPM 1000000U     /* 100 % */

/* D8 wear table, t_clip buckets -> weight per event in ppm of MOV life (= 1e6 / N pulses).
 * PLACEHOLDERS: N from the TMOV20RP275E pulse-rating curve with an assumed worst-case current
 * per bucket; the t_clip -> current mapping must be calibrated with a surge generator (S4). */
static const struct { uint16_t max_us; uint32_t ppm; } wearTable[] = {
  { 20U,    100U },      /* W1: <= ~100 A, N ~ 10,000 */
  { 50U,    1000U },     /* W2: <= ~1 kA,  N ~ 1,000 */
  { 200U,   50000U },    /* W3: <= ~5 kA,  N ~ 20 */
  { 0xFFFFU, 1000000U }, /* W4: ~ I max,   N = 1 */
};

const char *const Surge_MovNames[SURGE_MOVS] = { "R120", "R102", "R107", "R113", "R119" };

static SurgeStatus st;
static SurgeEvent recent[SURGE_RECENT] __attribute__((section(".ccmbss")));   /* CPU only */
static uint32_t recentHead, recentCount;
static volatile uint32_t lastSwitchMs;
static volatile bool switchSeen;

static uint32_t nowMs(void) { return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS); }

void Surge_NoteSwitch(uint8_t mask)
{
  (void)mask;
  lastSwitchMs = nowMs();
  switchSeen = true;
}

static uint8_t pop4(uint8_t m) { return (uint8_t)((m & 1U) + ((m >> 1) & 1U) + ((m >> 2) & 1U) + ((m >> 3) & 1U)); }

static uint8_t readDiagMask(void)
{
  uint8_t m = 0U;
  if (HAL_GPIO_ReadPin(DIAG_S1_GPIO_Port, DIAG_S1_Pin) == GPIO_PIN_SET) m |= 1U;
  if (HAL_GPIO_ReadPin(DIAG_S2_GPIO_Port, DIAG_S2_Pin) == GPIO_PIN_SET) m |= 2U;
  if (HAL_GPIO_ReadPin(DIAG_S3_GPIO_Port, DIAG_S3_Pin) == GPIO_PIN_SET) m |= 4U;
  if (HAL_GPIO_ReadPin(DIAG_S4_GPIO_Port, DIAG_S4_Pin) == GPIO_PIN_SET) m |= 8U;
  return m;
}

/* Lines with the NC contact closed (latch LOW = coil off = load on). Unknown state counts
 * as all ON, which charges more MOVs (conservative). */
static uint8_t onLines(void)
{
  ControlSnapshot c;
  Control_GetSnapshot(&c);
  if (!c.available || !c.state_known) return 0x0FU;
  return (uint8_t)(~c.latch & 0x0FU);
}

static uint32_t wearFor(uint16_t tClipUs)
{
  if (tClipUs == 0U) return 0U;   /* W0: not clipped, the MOV barely conducts */
  for (unsigned int i = 0; i < sizeof(wearTable) / sizeof(wearTable[0]); i++)
    if (tClipUs <= wearTable[i].max_us) return wearTable[i].ppm;
  return WEAR_REPLACE_PPM;
}

static uint16_t usOf(uint32_t samples, float fastHz)
{
  float us = (float)samples * 1e6f / fastHz;
  return us > 65535.0f ? 65535U : (uint16_t)(us + 0.5f);
}

void Surge_Process(const SurgeRaw *r, uint32_t now_seq, float fast_hz)
{
  if (fast_hz < 1000.0f) fast_hz = 128000.0f;
  SurgeEvent e;
  memset(&e, 0, sizeof(e));
  uint32_t ageMs = (uint32_t)((float)(now_seq - r->start_seq) * 1000.0f / fast_hz);
  e.up_ms = nowMs() - ageMs;
  e.rtc_s = Boot_RtcSeconds() - (ageMs + 500U) / 1000U;
  e.on_mask = onLines();

  if ((r->flags & (SURGE_RAW_STUCK | SURGE_RAW_FORCED)) && !(r->flags & SURGE_RAW_CT_ONLY)) {
    /* AMC fail-safe output or a sustained overvoltage (the PQ swell logic reports that) */
    taskENTER_CRITICAL();
    st.ignored++;
    taskEXIT_CRITICAL();
    (void)DebugLog_Printf("SURGE: ignored %s event, lines %X\r\n", (r->flags & SURGE_RAW_FORCED) ? "forced" : "stuck",
        r->mask_all);
    return;
  }

  /* raw figures: max over the lines first seen */
  uint8_t m = r->mask_first ? r->mask_first : r->mask_all;
  uint16_t peak = 0U, over = 0U, clip = 0U;
  for (unsigned int ch = 0; ch < SURGE_LINES; ch++) {
    if (!(r->mask_all & (1U << ch))) continue;
    if (r->peak[ch] > peak) peak = r->peak[ch];
    if (r->over[ch] > over) over = r->over[ch];
    if (r->clip[ch] > clip) clip = r->clip[ch];
  }
  e.mask = m;
  e.negative = (uint8_t)(r->negative & m);
  float pv = (float)peak * (3.0f / 4096.0f * 200.1f * 10.0f);
  e.peak_dv = pv > 65535.0f ? 65535U : (uint16_t)(pv + 0.5f);
  e.t_over_us = usOf(over, fast_hz);
  e.t_clip_us = usOf(clip, fast_hz);
  if (r->flags & SURGE_RAW_CT_ONLY) e.level = 0U;
  else if (clip) e.level = e.t_over_us >= L4_T_OVER_US ? 4U : 3U;
  else e.level = peak >= SURGE_L2_COUNTS ? 2U : 1U;

  /* type (5, 5.2) */
  uint8_t on = e.on_mask, off = (uint8_t)(~on & 0x0FU);
  uint8_t diag = readDiagMask();
  if (r->flags & SURGE_RAW_CT_ONLY) e.cm_reason |= SURGE_CM_CT;
  if ((m & on) && (m & off)) e.cm_reason |= SURGE_CM_ON_OFF;
  if ((diag & m) != m) e.cm_reason |= SURGE_CM_DIAG;
  int32_t sinceSwitch = (int32_t)(e.up_ms - lastSwitchMs);   /* -5 ms: start-time conversion error */
  /* Switching wins: a relay that opens or closes disturbs ON and OFF lines (and the CT) at once. */
  if (r->flags & SURGE_RAW_TEST) { e.type = SURGE_T_TEST; e.cm_reason = 0U; }
  else if (switchSeen && sinceSwitch >= -5 && sinceSwitch <= (int32_t)SWITCH_WINDOW_MS) { e.type = SURGE_T_SWITCHING; e.cm_reason = 0U; }
  else if (e.cm_reason) e.type = SURGE_T_CM_SUSPECT;
  else e.type = SURGE_T_SURGE;

  /* origin (D3) */
  if (!(m & on)) e.origin = m ? SURGE_O_LOAD_SIDE : SURGE_O_UNKNOWN;     /* only OFF lines: load side */
  else if (pop4(on) >= 2U) e.origin = (m & on) == on ? SURGE_O_INCOMING : pop4(m) == 1U ? SURGE_O_LOAD_SIDE : SURGE_O_UNKNOWN;
  else e.origin = SURGE_O_INCOMING;                                      /* the single ON line */

  /* MOVs charged (conservative): every ON line is one node with the input MOV R120, so a
   * surge on any ON line loads R120 and all ON output MOVs; an OFF line loads only its own. */
  if (e.type == SURGE_T_SURGE) {
    if (m & on) e.mov_mask = (uint8_t)(1U | (on << 1));
    e.mov_mask |= (uint8_t)((m & off) << 1);
    e.wear_ppm = wearFor(e.t_clip_us);
  }

  taskENTER_CRITICAL();
  e.seq = ++st.seq;
  if (e.type == SURGE_T_TEST) { }                    /* self-test: shown, never counted */
  else if (e.type == SURGE_T_CM_SUSPECT) st.cm_suspect++;
  else {
    for (unsigned int ch = 0; ch < SURGE_LINES; ch++) {
      if (!(m & (1U << ch)) || e.level == 0U) continue;
      if (e.type == SURGE_T_SURGE) st.surge[ch][e.level - 1U]++; else st.switching[ch][e.level - 1U]++;
    }
    if (e.type == SURGE_T_SURGE) st.total_surge++; else st.total_switching++;
  }
  uint32_t worst = 0U;
  for (unsigned int k = 0; k < SURGE_MOVS; k++) {
    if (e.mov_mask & (1U << k)) {
      if (e.level == 3U) st.mov_l3[k]++;
      if (e.level == 4U) st.mov_l4[k]++;
      uint32_t w = st.mov_wear_ppm[k] + e.wear_ppm;
      st.mov_wear_ppm[k] = w < st.mov_wear_ppm[k] ? UINT32_MAX : w;
    }
    if (st.mov_wear_ppm[k] > worst) worst = st.mov_wear_ppm[k];
  }
  uint8_t wear = worst >= WEAR_REPLACE_PPM ? SURGE_WEAR_REPLACE : worst >= WEAR_WARN_PPM ? SURGE_WEAR_WARN : SURGE_WEAR_OK;
  bool wearChanged = wear > st.board_wear;
  if (wearChanged) st.board_wear = wear;    /* latched (D5) */
  st.last = e;
  st.has_last = true;
  recent[recentHead] = e;
  recentHead = (recentHead + 1U) % SURGE_RECENT;
  if (recentCount < SURGE_RECENT) recentCount++;
  taskEXIT_CRITICAL();

  (void)DebugLog_Printf("SURGE: #%lu %s %s L%u lines %X on %X peak %u.%u V t_over %u us t_clip %u us cm %X movs %X +%lu ppm\r\n",
      (unsigned long)e.seq, Surge_TypeName(e.type), Surge_OriginName(e.origin), e.level, e.mask, e.on_mask,
      e.peak_dv / 10U, e.peak_dv % 10U, e.t_over_us, e.t_clip_us, e.cm_reason, e.mov_mask, (unsigned long)e.wear_ppm);
  if (wearChanged) (void)DebugLog_Printf("SURGE: board wear %s\r\n", Surge_WearName(wear));
}

void Surge_Second(bool enabled, uint8_t en_mask)
{
  bool blind = enabled && (onLines() == 0U);
  taskENTER_CRITICAL();
  st.enabled = enabled;
  st.en_mask = enabled ? en_mask : 0U;
  st.blind = blind;
  if (blind) st.blind_s++;
  taskEXIT_CRITICAL();
}

void Surge_NoteLost(uint32_t n)
{
  taskENTER_CRITICAL();
  st.lost += n;
  taskEXIT_CRITICAL();
}

void Surge_NoteCtDip(void)
{
  taskENTER_CRITICAL();
  st.ignored++;
  taskEXIT_CRITICAL();
  (void)DebugLog_Printf("SURGE: ignored CT spike at an AC dip\r\n");
}

void Surge_GetStatus(SurgeStatus *out)
{
  taskENTER_CRITICAL();
  *out = st;
  taskEXIT_CRITICAL();
}

bool Surge_GetRecentAt(uint32_t i, SurgeEvent *out)
{
  bool ok = false;
  taskENTER_CRITICAL();
  if (i < recentCount) { *out = recent[(recentHead + SURGE_RECENT - 1U - i) % SURGE_RECENT]; ok = true; }
  taskEXIT_CRITICAL();
  return ok;
}

uint32_t Surge_GetRecent(SurgeEvent *out, uint32_t max)
{
  uint32_t n = 0U;
  taskENTER_CRITICAL();
  uint32_t cnt = recentCount < max ? recentCount : max;
  for (; n < cnt; n++) out[n] = recent[(recentHead + SURGE_RECENT - 1U - n) % SURGE_RECENT];
  taskEXIT_CRITICAL();
  return n;
}

const char *Surge_TypeName(uint8_t t)
{
  return t == SURGE_T_SWITCHING ? "switching" : t == SURGE_T_CM_SUSPECT ? "cm_suspect" : t == SURGE_T_TEST ? "test" : "surge";
}
const char *Surge_OriginName(uint8_t o)
{
  return o == SURGE_O_INCOMING ? "incoming" : o == SURGE_O_LOAD_SIDE ? "load_side" : "unknown";
}
const char *Surge_WearName(uint8_t w)
{
  return w == SURGE_WEAR_REPLACE ? "REPLACE_BOARD" : w == SURGE_WEAR_WARN ? "WARN" : "OK";
}
