#include "control.h"
#include "main.h"
#include "pca9536.h"
#include "debug_log.h"
#include "supervisor.h"
#include "storage.h"
#include "surge.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include <string.h>

extern RTC_HandleTypeDef hrtc;

/* PB3 Vin_Detect, after F101 (decision S2-3). HIGH = 24 V present, observed on the
 * bench 2026-11-23 with 24 V connected; confirm by removing 24 V (open item H2). */
#define VIN_PRESENT_LEVEL GPIO_PIN_SET
#define VIN_EXTI_LINE Vin_Detect_Pin            /* EXTI line 3 */
#define CONFIRM_LOSS_SAMPLES 3U                 /* 1 ms apart (S4-2; tune with H4) */
#define CONFIRM_RETURN_MS 200U                  /* within the 100-500 ms window */
#define POLL_MS 20U
#define READBACK_PERIOD_MS 1000U
#define UNKNOWN_RETRY_MS 500U
#define QUEUE_LEN 8U
#define OUTCOME_HISTORY 16U

#define NOTIFY_QUEUE 0x01U
#define NOTIFY_SUPPLY_EDGE 0x02U

/* pending_restore in RTC backup registers (docs/architecture/drivers/bkp-rtc.md):
 * DR1 = magic | channel mask (written last, cleared first), DR2/DR3 = durations
 * CH1|CH2 and CH3|CH4 (seconds, 16 bit each), DR4 = check value. */
#define BKP_PENDING_MAGIC 0x50520000U
#define BKP_PENDING_MAGIC_MASK 0xFFFF0000U

/* Retained relay state (0.13.0): BKP9R = magic | (~mask & 0xF) << 4 | mask, where mask =
 * channels whose steady command is OFF (latch HIGH; a running power-cycle counts as ON, its
 * goal). VBAT (CR1220) keeps it when the board and the battery are both gone. The PCA9536
 * latch stays the first copy (battery powered); this one is used only when the expander lost
 * power and its pins came back as inputs (I4 since 0.13.0). */
#define BKP_RETAIN_MAGIC 0x524C0000U
#define BKP_RETAIN_MAGIC_MASK 0xFFFF0000U
#define RETAIN_EVENT_WAIT_MS 60000U     /* give up posting the boot event if storage never starts */

typedef struct { ControlRequest req; uint32_t id; } QueuedRequest;

static StaticTask_t tcb;
static uint32_t stack[512] __attribute__((section(".ccmram")));  /* never used for DMA */
static StaticQueue_t queueStorage;
static uint8_t queueBuffer[QUEUE_LEN * sizeof(QueuedRequest)];
static QueueHandle_t queue;
static TaskHandle_t task;

/* Shared with other tasks: protected by short critical sections. */
static uint32_t nextId = 1;
static CtrlOutcome outcomes[OUTCOME_HISTORY];
static ControlSnapshot published;

/* Owned by the Control task only. */
static uint8_t latch, config;
static bool stateKnown, coilSupply, releasePending, supplyCandidate;
static TickType_t supplySince, lastReadback;
static bool cycleActive[CONTROL_CHANNELS];
static TickType_t cycleDeadline[CONTROL_CHANNELS];
static uint16_t cycleDuration[CONTROL_CHANNELS];
static uint32_t cycleRequest[CONTROL_CHANNELS];
static uint8_t restoreRetry;
static CtrlSource lastSource[CONTROL_CHANNELS];
static uint32_t glitches, releases;
static const char *bootNote = "not started";
static uint8_t retainedSaved = 0xFFU;    /* last mask written to BKP9R, 0xFF = not yet */
static bool retainReady;                 /* boot reconcile done: BKP9R follows the latch */
static uint8_t releaseMask;              /* power-cycles to end after a supply loss (I2C retry) */
static uint8_t bootFresh, bootRestored;  /* expander pins that were inputs at boot / set OFF from BKP9R */
static bool bootRetainValid, bootExpanderRead, retainEventPending;
static const char *retainNote = "not started";

/* Channel enable (0.14.0). Written by the Control task (and once at boot by Control_LoadEnabled),
 * read by every task and the Acquisition DMA interrupt. */
static volatile uint8_t enabledMask = CONTROL_ALL_CHANNELS;
static bool persistPending;               /* new mask not yet queued to Storage */
static TickType_t enforceLast;
static volatile uint32_t enableResultId;  /* last CTRL_SET_ENABLE request and the coils it released */
static volatile uint8_t enableResultReleased;

/* ---- outcomes ----------------------------------------------------------- */

static void outcomeNew(uint32_t id)
{
  CtrlOutcome *o = &outcomes[id % OUTCOME_HISTORY];
  o->request_id = id; o->state = OUT_PENDING; o->reason = NULL;
}

static void outcomeSet(uint32_t id, CtrlOutcomeState state, const char *reason)
{
  taskENTER_CRITICAL();
  CtrlOutcome *o = &outcomes[id % OUTCOME_HISTORY];
  if (o->request_id == id) { o->state = state; o->reason = reason; }
  taskEXIT_CRITICAL();
}

bool Control_GetOutcome(uint32_t request_id, CtrlOutcome *out)
{
  bool found;
  taskENTER_CRITICAL();
  const CtrlOutcome *o = &outcomes[request_id % OUTCOME_HISTORY];
  found = request_id != 0U && o->request_id == request_id;
  if (found) *out = *o;
  taskEXIT_CRITICAL();
  return found;
}

/* ---- expander access (Control is the only writer after boot) ------------ */

static bool readBack(void)
{
  PCA9536_Registers r;
  lastReadback = xTaskGetTickCount();
  if (PCA9536_ReadRegisters(&r) == I2C_BUS_OK) {
    latch = r.output & CONTROL_ALL_CHANNELS;
    config = r.config & CONTROL_ALL_CHANNELS;
    stateKnown = true;
    return true;
  }
  stateKnown = false;  /* I3: no command writes until a read succeeds */
  return false;
}

static bool writeLatch(uint8_t mask, uint8_t value)
{
  Surge_NoteSwitch(mask);   /* contact transients in the next 50 ms are "switching", not surges */
  if (PCA9536_WriteMasked(mask, value) != I2C_BUS_OK) { stateKnown = false; return false; }
  return readBack() && (latch & mask) == (value & mask);
}

/* ---- pending_restore ----------------------------------------------------- */

static uint32_t bkpCheck(uint32_t mask, uint32_t d01, uint32_t d23)
{
  return (d01 * 2654435761U) ^ (d23 * 40503U) ^ mask ^ 0x5A5AA5A5U;
}

static uint8_t activeMask(void)
{
  uint8_t m = 0;
  for (unsigned int ch = 0; ch < CONTROL_CHANNELS; ch++) if (cycleActive[ch]) m |= (uint8_t)(1U << ch);
  return m;
}

static void bkpWritePending(void)
{
  uint8_t mask = activeMask();
  HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR1, 0U);  /* invalidate first */
  if (mask == 0U) return;
  uint32_t d01 = cycleDuration[0] | ((uint32_t)cycleDuration[1] << 16);
  uint32_t d23 = cycleDuration[2] | ((uint32_t)cycleDuration[3] << 16);
  HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR2, d01);
  HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR3, d23);
  HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR4, bkpCheck(mask, d01, d23));
  HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR1, BKP_PENDING_MAGIC | mask);  /* valid last */
}

static bool bkpReadPending(uint8_t *mask, uint16_t duration[CONTROL_CHANNELS])
{
  uint32_t head = HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_DR1);
  if ((head & BKP_PENDING_MAGIC_MASK) != BKP_PENDING_MAGIC) return false;
  uint32_t m = head & CONTROL_ALL_CHANNELS;
  uint32_t d01 = HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_DR2), d23 = HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_DR3);
  if (m == 0U || HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_DR4) != bkpCheck(m, d01, d23)) return false;
  *mask = (uint8_t)m;
  duration[0] = (uint16_t)d01; duration[1] = (uint16_t)(d01 >> 16);
  duration[2] = (uint16_t)d23; duration[3] = (uint16_t)(d23 >> 16);
  return true;
}

/* ---- power-cycle bookkeeping -------------------------------------------- */

/* Cancel timers on channels in mask; older requests become SUPERSEDED (S5-3). */
static void supersedeCycles(uint8_t mask, uint32_t byRequest, const char *reason)
{
  bool changed = false;
  for (unsigned int ch = 0; ch < CONTROL_CHANNELS; ch++) {
    if (!(mask & (1U << ch)) || !cycleActive[ch]) continue;
    if (cycleRequest[ch] != byRequest) outcomeSet(cycleRequest[ch], OUT_SUPERSEDED, reason);
    cycleActive[ch] = false;
    restoreRetry &= (uint8_t)~(1U << ch);
    changed = true;
  }
  if (changed) bkpWritePending();
}

static void cyclesTick(void)
{
  TickType_t now = xTaskGetTickCount();
  uint8_t due = restoreRetry;
  for (unsigned int ch = 0; ch < CONTROL_CHANNELS; ch++)
    if (cycleActive[ch] && (int32_t)(now - cycleDeadline[ch]) >= 0) { due |= (uint8_t)(1U << ch); cycleActive[ch] = false; }
  if (due == 0U) return;
  bkpWritePending();
  /* I2 (b): finishing the user's timed command. */
  if (writeLatch(due, 0U)) {
    restoreRetry = 0U;
    (void)DebugLog_Printf("CTRL: power-cycle finished, latch LOW on mask %X\r\n", due);
  } else {
    restoreRetry = due;  /* keep trying; the load stays off until this succeeds */
    (void)DebugLog_Printf("CTRL: power-cycle restore failed on mask %X, retrying\r\n", due);
  }
}

/* ---- rule (c): 24 V coil supply ----------------------------------------- */

static bool vinPresent(void) { return HAL_GPIO_ReadPin(Vin_Detect_GPIO_Port, Vin_Detect_Pin) == VIN_PRESENT_LEVEL; }

/* I2 (c), since 0.13.0: with no coil supply every coil is off, so a running power-cycle has
 * reached its goal (load on): end it with latch LOW. Steady OFF commands keep their latch HIGH
 * (the expander runs on the battery) and act again as soon as 24 V returns: retained state.
 * Before 0.13.0 every latch was released here, so loads always came back ON. */
static void releaseCycles(void)
{
  uint8_t m = (uint8_t)(activeMask() | restoreRetry | releaseMask);
  if (m == 0U) { releasePending = false; return; }
  supersedeCycles(m, 0U, "SUPPLY_LOSS");
  restoreRetry = 0U;
  if (writeLatch(m, 0U)) {
    releaseMask = 0U;
    releasePending = false;
    releases++;
    (void)DebugLog_Printf("CTRL: 24 V lost, power-cycle ended (latch LOW) on mask %X (rule c)\r\n", m);
    Storage_LogEvent(ST_EV_RULE_C, (int32_t)m, 0, 0, 0);   /* non-blocking, after the write */
  } else {
    releaseMask = m;
    releasePending = true;  /* the expander still has power from the battery: retry */
  }
}

/* BKP9R follows the steady command. Only while the expander pins are outputs: an input
 * pin means the expander lost power and the saved value is still the one to restore. */
static void retainSync(void)
{
  if (!retainReady || !stateKnown || config != 0U) return;
  uint8_t m = (uint8_t)(latch & (uint8_t)~(activeMask() | restoreRetry | releaseMask) & CONTROL_ALL_CHANNELS);
  if (m == retainedSaved) return;
  HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR9, BKP_RETAIN_MAGIC | ((uint32_t)(~m & 0x0FU) << 4) | m);
  retainedSaved = m;
}

uint8_t Control_BootRetainedOffMask(bool *valid)
{
  uint32_t v = HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_DR9);
  uint8_t m = (uint8_t)(v & 0x0FU);
  bootRetainValid = (v & BKP_RETAIN_MAGIC_MASK) == BKP_RETAIN_MAGIC && (v & 0xFF00U) == 0U &&
                    ((v >> 4) & 0x0FU) == (uint32_t)(~m & 0x0FU);
  if (valid != NULL) *valid = bootRetainValid;
  return bootRetainValid ? m : 0U;
}

void Control_NoteBootExpander(bool read_ok, uint8_t config_before, uint8_t preload)
{
  bootExpanderRead = read_ok;
  bootFresh = read_ok ? (uint8_t)(config_before & CONTROL_ALL_CHANNELS) : 0U;
  bootRestored = (uint8_t)(bootFresh & preload);
}

static void evaluateSupply(bool edge)
{
  TickType_t now = xTaskGetTickCount();
  if (!vinPresent()) {
    supplyCandidate = false;
    bool mustCheck = edge || coilSupply || releasePending || activeMask() || restoreRetry;
    if (mustCheck) {
      bool lost = true;
      for (unsigned int i = 0; i < CONFIRM_LOSS_SAMPLES; i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
        if (vinPresent()) { lost = false; break; }
      }
      if (!lost) {
        glitches++;
      } else {
        bool wasPresent = coilSupply;
        if (coilSupply) (void)DebugLog_Printf("CTRL: 24 V coil supply lost\r\n");
        coilSupply = false;
        releaseCycles();                     /* rule (c) first, logging after */
        if (wasPresent) Storage_LogEvent(ST_EV_SUPPLY, 0, 0, 0, 0);
      }
    }
  } else if (!coilSupply) {
    if (!supplyCandidate) { supplyCandidate = true; supplySince = now; }
    else if (now - supplySince >= pdMS_TO_TICKS(CONFIRM_RETURN_MS)) {
      supplyCandidate = false;
      coilSupply = true;
      (void)DebugLog_Printf("CTRL: 24 V coil supply present\r\n");
      Storage_LogEvent(ST_EV_SUPPLY, 1, 0, 0, 0);
    }
  }
  if (edge) {
    EXTI->PR = VIN_EXTI_LINE;    /* drop edges seen while confirming */
    EXTI->IMR |= VIN_EXTI_LINE;  /* re-arm */
  }
}

void EXTI3_IRQHandler(void)
{
  if (EXTI->PR & VIN_EXTI_LINE) {
    EXTI->PR = VIN_EXTI_LINE;
    EXTI->IMR &= ~VIN_EXTI_LINE;  /* masked until the task has confirmed */
    BaseType_t wake = pdFALSE;
    if (task != NULL) xTaskNotifyFromISR(task, NOTIFY_SUPPLY_EDGE, eSetBits, &wake);
    portYIELD_FROM_ISR(wake);
  }
}

/* ---- commands ------------------------------------------------------------ */

/* Channels whose coil must be released before they are disabled: latch HIGH on an output pin,
 * or a power-cycle / retry still owning the pin. */
static uint8_t heldMask(uint8_t m)
{
  return (uint8_t)(m & (((uint8_t)(latch & (uint8_t)~config)) | activeMask() | restoreRetry | releaseMask));
}

/* Cancel power-cycles on m and write latch LOW where the coil is energized (I2 (d)/(e)).
 * *released: pins written LOW. false: the I2C write failed (the retry is left to the caller). */
static bool releaseChannels(uint8_t m, uint32_t byRequest, uint8_t *released)
{
  uint8_t hold = heldMask(m), hi = (uint8_t)(m & latch & (uint8_t)~config);
  *released = 0U;
  if (hold == 0U) return true;
  supersedeCycles(m, byRequest, "CHANNEL_DISABLED");
  restoreRetry &= (uint8_t)~m;
  releaseMask &= (uint8_t)~m;
  if (hi == 0U) return true;
  if (!writeLatch(hi, 0U)) return false;
  *released = hi;
  return true;
}

static void persistEnabled(void)
{
  if (!persistPending) return;
  if (Storage_SetChannelMask(enabledMask)) persistPending = false;
}

/* I2 (e): a disabled channel never stays cut. Covers the boot (stored mask loaded after the
 * expander init, BKP9R restore, resumed power-cycle) and any later surprise. Once a second. */
static void enforceDisabled(void)
{
  uint8_t dis = (uint8_t)(~enabledMask & CONTROL_ALL_CHANNELS);
  if (dis == 0U || !stateKnown || heldMask(dis) == 0U) return;
  TickType_t now = xTaskGetTickCount();
  if (enforceLast != 0U && now - enforceLast < pdMS_TO_TICKS(READBACK_PERIOD_MS)) return;
  enforceLast = now;
  uint8_t rel = 0U;
  bool ok = releaseChannels(dis, 0U, &rel);
  (void)DebugLog_Printf("CTRL: disabled channels %X held, coil release on %X %s\r\n", dis, rel, ok ? "done" : "FAILED (retry)");
  if (ok && rel != 0U)
    Storage_LogEvent(ST_EV_CHANNELS, (int32_t)enabledMask, (int32_t)enabledMask, (int32_t)(SRC_SYSTEM | ((uint32_t)rel << 8)), 0);
}

static void processEnable(const QueuedRequest *q)
{
  const ControlRequest *r = &q->req;
  uint8_t old = enabledMask, en = (uint8_t)(r->channel_mask & CONTROL_ALL_CHANNELS);
  uint8_t dis = (uint8_t)(old & (uint8_t)~en), rel = 0U;
  if (en == old) { outcomeSet(q->id, OUT_APPLIED, NULL); return; }
  if (!Storage_ConfigWritable()) { outcomeSet(q->id, OUT_REJECTED, "STORAGE"); return; }
  if (dis != 0U) {
    if (!stateKnown) (void)readBack();
    if (!stateKnown) { outcomeSet(q->id, OUT_REJECTED, "STATE_UNKNOWN"); return; }
    /* I2 (d): release first, then disable. */
    if (!releaseChannels(dis, q->id, &rel)) {
      restoreRetry |= (uint8_t)(dis & latch & (uint8_t)~config);   /* the load comes back on as soon as I2C works */
      outcomeSet(q->id, stateKnown ? OUT_FAILED : OUT_UNKNOWN, "I2C");
      (void)DebugLog_Printf("CTRL: enable mask %X -> %X refused, coil release on %X failed\r\n", old, en, dis);
      return;
    }
  }
  enabledMask = en;
  persistPending = true;
  persistEnabled();
  taskENTER_CRITICAL();
  enableResultId = q->id; enableResultReleased = rel;
  taskEXIT_CRITICAL();
  outcomeSet(q->id, OUT_APPLIED, NULL);
  (void)DebugLog_Printf("CTRL: channel enable mask %X -> %X (src %u), coil released on %X\r\n", old, en, (unsigned)r->source, rel);
  Storage_LogEvent(ST_EV_CHANNELS, (int32_t)old, (int32_t)en, (int32_t)((uint32_t)r->source | ((uint32_t)rel << 8)), 0);
}

static void process(const QueuedRequest *q)
{
  const ControlRequest *r = &q->req;
  if (r->type == CTRL_SET_ENABLE) { processEnable(q); return; }
  uint8_t m = r->channel_mask & CONTROL_ALL_CHANNELS;
  if (m & (uint8_t)~enabledMask) { outcomeSet(q->id, OUT_REJECTED, "CHANNEL_DISABLED"); return; }
  if (!stateKnown) (void)readBack();
  if (!stateKnown) { outcomeSet(q->id, OUT_REJECTED, "STATE_UNKNOWN"); return; }
  if (config & m) { outcomeSet(q->id, OUT_REJECTED, "DIRECTION"); return; }
  if (r->type == CTRL_POWER_CYCLE && !coilSupply) {  /* SET_OFF is kept and acts when 24 V returns */
    outcomeSet(q->id, OUT_REJECTED, "NO_COIL_SUPPLY"); return;
  }
  bool ok = true;
  TickType_t now = xTaskGetTickCount();
  switch (r->type) {
    case CTRL_SET_ON:
      supersedeCycles(m, q->id, NULL);
      ok = writeLatch(m, 0U);
      break;
    case CTRL_SET_OFF:
      supersedeCycles(m, q->id, NULL);  /* a running cycle becomes OFF hold */
      ok = writeLatch(m, m);
      break;
    case CTRL_POWER_CYCLE:
      supersedeCycles(m, q->id, NULL);  /* restart: the load does not come on in between */
      for (unsigned int ch = 0; ch < CONTROL_CHANNELS; ch++) {
        if (!(m & (1U << ch))) continue;
        cycleActive[ch] = true;
        cycleDuration[ch] = r->duration_s;
        cycleDeadline[ch] = now + pdMS_TO_TICKS((uint32_t)r->duration_s * 1000U);
        cycleRequest[ch] = q->id;
      }
      bkpWritePending();  /* before the latch changes, so a reset can finish it */
      ok = writeLatch(m, m);
      if (!ok) supersedeCycles(m, 0U, NULL);
      break;
    case CTRL_CANCEL_CYCLE: {
      uint8_t running = m & activeMask();
      supersedeCycles(running, q->id, "CANCELLED");
      ok = running ? writeLatch(running, 0U) : true;
      break;
    }
    case CTRL_SET_ENABLE:   /* handled by processEnable */
      break;
  }
  for (unsigned int ch = 0; ch < CONTROL_CHANNELS; ch++) if (m & (1U << ch)) lastSource[ch] = r->source;
  outcomeSet(q->id, ok ? OUT_APPLIED : (stateKnown ? OUT_FAILED : OUT_UNKNOWN), ok ? NULL : "I2C");
  (void)DebugLog_Printf("CTRL: request %lu type %u mask %X src %u -> %s\r\n", (unsigned long)q->id,
      (unsigned)r->type, m, (unsigned)r->source, ok ? "APPLIED" : "FAILED");
  Storage_LogEvent(ST_EV_RELAY, (int32_t)q->id, (int32_t)r->type,
      (int32_t)((m & 0xFFU) | ((uint32_t)r->source << 8) | ((ok ? 1U : 0U) << 16)), 0);
}

/* ---- snapshot ------------------------------------------------------------ */

static void publish(void)
{
  ControlSnapshot s;
  memset(&s, 0, sizeof(s));
  TickType_t now = xTaskGetTickCount();
  s.available = true;
  s.state_known = stateKnown;
  s.coil_supply = coilSupply;
  s.latch = latch;
  s.config = config;
  for (unsigned int ch = 0; ch < CONTROL_CHANNELS; ch++) {
    uint8_t bit = (uint8_t)(1U << ch);
    if (!stateKnown) s.effective[ch] = EFF_UNKNOWN;
    else if ((config & bit) || !(latch & bit) || !coilSupply) s.effective[ch] = EFF_ON;
    else s.effective[ch] = EFF_OFF;
    if (cycleActive[ch]) {
      int32_t left = (int32_t)(cycleDeadline[ch] - now);
      s.cycle_remaining_s[ch] = left > 0 ? (uint16_t)((left + configTICK_RATE_HZ - 1) / configTICK_RATE_HZ) : 0U;
    }
    s.last_source[ch] = lastSource[ch];
  }
  s.commanded_off = stateKnown ? (uint8_t)(latch & (uint8_t)~config & CONTROL_ALL_CHANNELS) : 0U;
  s.retained_off = retainedSaved == 0xFFU ? 0U : retainedSaved;
  s.retain_note = retainNote;
  s.enabled = enabledMask;
  s.glitch_count = glitches;
  s.supply_releases = releases;
  s.boot_note = bootNote;
  taskENTER_CRITICAL();
  published = s;
  taskEXIT_CRITICAL();
}

static volatile bool localLock;
static volatile TickType_t localLockUntil;

void Control_LocalLock(bool on)
{
  taskENTER_CRITICAL();
  localLock = on;
  localLockUntil = xTaskGetTickCount() + pdMS_TO_TICKS(15000);
  taskEXIT_CRITICAL();
}

static bool localLockActive(void)
{
  return localLock && (int32_t)(localLockUntil - xTaskGetTickCount()) > 0;
}

void Control_GetSnapshot(ControlSnapshot *out)
{
  taskENTER_CRITICAL();
  *out = published;
  taskEXIT_CRITICAL();
  out->local_lock = localLockActive();
}

/* ---- boot ---------------------------------------------------------------- */

static void bootReconcile(void)
{
  for (unsigned int i = 0; i < 3U && !readBack(); i++) vTaskDelay(pdMS_TO_TICKS(50));
  bool present = true;
  for (unsigned int i = 0; i < CONFIRM_LOSS_SAMPLES && present; i++) {
    present = vinPresent();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
  coilSupply = present;

  uint8_t mask;
  uint16_t duration[CONTROL_CHANNELS];
  if (!bkpReadPending(&mask, duration)) {
    bootNote = "no pending power-cycle";
  } else if (!stateKnown) {
    bootNote = "pending power-cycle kept: expander state unknown";  /* re-checked next boot */
  } else {
    TickType_t now = xTaskGetTickCount();
    uint8_t resumed = 0;
    for (unsigned int ch = 0; ch < CONTROL_CHANNELS; ch++) {
      uint8_t bit = (uint8_t)(1U << ch);
      /* Resume only where the coil is still commanded on; a LOW latch means the
       * expander lost power or the cycle already ended (I4: nothing restored). */
      if (!(mask & bit) || (config & bit) || !(latch & bit) || duration[ch] == 0U) continue;
      cycleActive[ch] = true;
      cycleDuration[ch] = duration[ch];
      /* Full duration from boot: the load stays off a bit longer, never shorter. */
      cycleDeadline[ch] = now + pdMS_TO_TICKS((uint32_t)duration[ch] * 1000U);
      cycleRequest[ch] = 0U;
      resumed |= bit;
    }
    bootNote = resumed ? "pending power-cycle resumed after reset" : "pending power-cycle dropped (latch low)";
    bkpWritePending();
    (void)DebugLog_Printf("CTRL: pending power-cycle mask %X, resumed %X\r\n", mask, resumed);
  }
  if (!bootExpanderRead) retainNote = "expander not read at boot: state unknown";
  else if (bootFresh == 0U) retainNote = "relay state kept by the expander (battery)";
  else if (bootRestored != 0U) retainNote = "expander lost power: OFF restored from backup register";
  else if (bootRetainValid) retainNote = "expander lost power: backup register says all ON";
  else retainNote = "expander lost power, no saved state: all ON";
  if (bootExpanderRead && bootFresh != 0U) {
    (void)DebugLog_Printf("CTRL: expander pins %X were inputs (lost power); backup register %s, OFF restored on %X\r\n",
        bootFresh, bootRetainValid ? "valid" : "not valid", bootRestored);
    retainEventPending = true;  /* storage starts after Control: posted from the task loop */
  }
  if (!coilSupply) releaseCycles();  /* rule (c) also applies at boot: power-cycles end ON */
  retainReady = true;
  retainSync();
  (void)DebugLog_Printf("CTRL: start latch=%X config=%X known=%u coil_supply=%u (%s; %s)\r\n",
      latch, config, stateKnown, coilSupply, bootNote, retainNote);
}

static void postRetainEvent(void)
{
  if (!retainEventPending) return;
  StStatus st;
  Storage_GetStatus(&st);
  if (st.state == ST_STATE_READY || st.state == ST_STATE_MIGRATING) {
    Storage_LogEvent(ST_EV_RETAIN, (int32_t)bootRestored, (int32_t)bootFresh, bootRetainValid ? 1 : 0, 0);
    retainEventPending = false;
  } else if (xTaskGetTickCount() >= pdMS_TO_TICKS(RETAIN_EVENT_WAIT_MS)) {
    retainEventPending = false;  /* safe mode or no flash: the boot log line stays */
  }
}

static void controlTask(void *argument)
{
  (void)argument;
  bootReconcile();
  GPIO_InitTypeDef gpio = {0};
  gpio.Pin = Vin_Detect_Pin;
  gpio.Mode = GPIO_MODE_IT_RISING_FALLING;
  gpio.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(Vin_Detect_GPIO_Port, &gpio);
  HAL_NVIC_SetPriority(EXTI3_IRQn, 5, 0);  /* FreeRTOS-compatible */
  HAL_NVIC_EnableIRQ(EXTI3_IRQn);
  publish();

  for (;;) {
    uint32_t bits = 0;
    (void)xTaskNotifyWait(0U, 0xFFFFFFFFU, &bits, pdMS_TO_TICKS(POLL_MS));
    evaluateSupply((bits & NOTIFY_SUPPLY_EDGE) != 0U);  /* rule (c) before queued commands */
    QueuedRequest q;
    while (xQueueReceive(queue, &q, 0) == pdTRUE) process(&q);
    cyclesTick();
    TickType_t now = xTaskGetTickCount();
    if (now - lastReadback >= pdMS_TO_TICKS(stateKnown ? READBACK_PERIOD_MS : UNKNOWN_RETRY_MS)) (void)readBack();
    enforceDisabled();
    persistEnabled();
    retainSync();
    postRetainEvent();
    Supervisor_ControlHeartbeat();
    publish();
  }
}

bool Control_Start(void)
{
  if (task != NULL) return true;
  HAL_PWR_EnableBkUpAccess();
  queue = xQueueCreateStatic(QUEUE_LEN, sizeof(QueuedRequest), queueBuffer, &queueStorage);
  if (queue == NULL) return false;
  task = xTaskCreateStatic(controlTask, "control", sizeof(stack) / sizeof(stack[0]), NULL,
      osPriorityAboveNormal, stack, &tcb);
  return task != NULL;
}

/* ---- submit -------------------------------------------------------------- */

CtrlSubmitResult Control_Submit(const ControlRequest *req, uint32_t *out_request_id)
{
  if (task == NULL || req == NULL) return CTRL_SUBMIT_NOT_READY;
  if (__get_IPSR() != 0U || req->type > CTRL_SET_ENABLE) return CTRL_SUBMIT_REJECTED_INVALID;
  bool enable = req->type == CTRL_SET_ENABLE;      /* mask 0 = every channel disabled: allowed */
  if ((!enable && req->channel_mask == 0U) || (req->channel_mask & ~CONTROL_ALL_CHANNELS) != 0U) return CTRL_SUBMIT_REJECTED_INVALID;
  if ((req->source == SRC_WEB || req->source == SRC_SERIAL || req->source == SRC_REMOTE) && localLockActive())
    return CTRL_SUBMIT_REJECTED_LOCAL_CONTROL;
  if (!enable && (req->channel_mask & (uint8_t)~enabledMask) != 0U) return CTRL_SUBMIT_REJECTED_CHANNEL_DISABLED;
  QueuedRequest q = { .req = *req, .id = 0U };
  if (req->type == CTRL_POWER_CYCLE) {
    if (q.req.duration_s == 0U) q.req.duration_s = CONTROL_DEFAULT_CYCLE_S;
    if (q.req.duration_s > CONTROL_MAX_CYCLE_S) return CTRL_SUBMIT_REJECTED_INVALID;
  }
  ControlSnapshot s;
  Control_GetSnapshot(&s);
  if (!enable && !s.state_known) return CTRL_SUBMIT_REJECTED_STATE_UNKNOWN;   /* enable: decided in the task */
  if (req->type == CTRL_POWER_CYCLE && !s.coil_supply)
    return CTRL_SUBMIT_REJECTED_NO_COIL_SUPPLY;  /* S5-5; SET_OFF is accepted since 0.13.0 */
  taskENTER_CRITICAL();
  q.id = nextId++;
  if (nextId == 0U) nextId = 1U;
  outcomeNew(q.id);
  taskEXIT_CRITICAL();
  if (xQueueSend(queue, &q, 0) != pdTRUE) { outcomeSet(q.id, OUT_REJECTED, "BUSY"); return CTRL_SUBMIT_BUSY; }
  (void)xTaskNotify(task, NOTIFY_QUEUE, eSetBits);
  if (out_request_id != NULL) *out_request_id = q.id;
  return CTRL_SUBMIT_ACCEPTED;
}

uint8_t Control_EnabledMask(void) { return enabledMask; }

void Control_LoadEnabled(uint8_t enabled)
{
  enabledMask = (uint8_t)(enabled & CONTROL_ALL_CHANNELS);   /* the Control task releases held coils */
  if (task != NULL) (void)xTaskNotify(task, NOTIFY_QUEUE, eSetBits);
  if (enabledMask != CONTROL_ALL_CHANNELS)
    (void)DebugLog_Printf("CTRL: channel enable mask %X from the stored config\r\n", enabledMask);
}

const char *Control_SetEnabled(uint8_t enabled, CtrlSource source, uint8_t *released)
{
  if (released != NULL) *released = 0U;
  if (enabled > CONTROL_ALL_CHANNELS) return "INVALID";
  ControlRequest req = { .type = CTRL_SET_ENABLE, .channel_mask = enabled, .duration_s = 0, .source = source };
  uint32_t id = 0;
  CtrlSubmitResult s = Control_Submit(&req, &id);
  if (s != CTRL_SUBMIT_ACCEPTED) return Control_SubmitResultName(s);
  CtrlOutcome o = { .state = OUT_PENDING };
  for (unsigned int i = 0; i < 150U; i++) {
    if (!Control_GetOutcome(id, &o) || o.state != OUT_PENDING) break;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  if (o.state == OUT_PENDING) return "TIMEOUT";
  if (o.state != OUT_APPLIED) return o.reason != NULL ? o.reason : Control_OutcomeName(o.state);
  if (released != NULL) {
    taskENTER_CRITICAL();
    if (enableResultId == id) *released = enableResultReleased;
    taskEXIT_CRITICAL();
  }
  return NULL;
}

const char *Control_OutcomeName(CtrlOutcomeState state)
{
  static const char *const names[] = {"PENDING", "APPLIED", "FAILED", "SUPERSEDED", "UNKNOWN", "REJECTED"};
  return (unsigned)state < sizeof(names) / sizeof(names[0]) ? names[state] : "UNKNOWN";
}

const char *Control_SubmitResultName(CtrlSubmitResult result)
{
  switch (result) {
    case CTRL_SUBMIT_ACCEPTED: return "ACCEPTED";
    case CTRL_SUBMIT_BUSY: return "BUSY";
    case CTRL_SUBMIT_REJECTED_INVALID: return "INVALID";
    case CTRL_SUBMIT_REJECTED_NO_COIL_SUPPLY: return "NO_COIL_SUPPLY";
    case CTRL_SUBMIT_REJECTED_STATE_UNKNOWN: return "STATE_UNKNOWN";
    case CTRL_SUBMIT_REJECTED_LOCAL_CONTROL: return "LOCAL_CONTROL";
    case CTRL_SUBMIT_REJECTED_CHANNEL_DISABLED: return "CHANNEL_DISABLED";
    default: return "NOT_READY";
  }
}
