#include "surge.h"
#include "storage.h"
#include "boot.h"
#include "control.h"
#include "debug_log.h"
#include "supervisor.h"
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
#define CK_MIN_GAP_S     60U          /* counter checkpoint at most once a minute (design 7) */
#define CK_IDLE_GAP_S    3600U        /* blind time / ignored / lost only: once an hour */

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
/* last latch writes (events reach Surge_Process up to ~1 s late, so one is not enough) */
#define SWITCH_HIST 4U
static volatile uint32_t switchMs[SWITCH_HIST];
static volatile uint8_t switchCount, switchHead;
/* checkpoint scheduling and rate limit (Acquisition task only) */
static bool ckDirty, ckMinor, ckNow;
static uint32_t ckAgeS = CK_MIN_GAP_S;           /* seconds since the last checkpoint request */
static uint32_t rateMinute = UINT32_MAX;
static uint8_t rateCount[SURGE_LINES + 1U];      /* stored this minute per line (+ CT-only) */
static uint16_t rateCollapsed;                   /* not stored this minute */
static uint8_t rateCollapsedMask;

static uint32_t nowMs(void) { return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS); }

bool Surge_InSwitchWindow(uint32_t up_ms)
{
  uint8_t n = switchCount;
  for (unsigned int i = 0; i < n && i < SWITCH_HIST; i++) {
    int32_t d = (int32_t)(up_ms - switchMs[i]);
    if (d >= -5 && d <= (int32_t)SWITCH_WINDOW_MS) return true;
  }
  return false;
}

void Surge_NoteSwitch(uint8_t mask)

{
  (void)mask;
  taskENTER_CRITICAL();
  switchMs[switchHead] = nowMs();
  switchHead = (uint8_t)((switchHead + 1U) % SWITCH_HIST);
  if (switchCount < SWITCH_HIST) switchCount++;
  taskEXIT_CRITICAL();
}

static uint8_t pop4(uint8_t m) { return (uint8_t)((m & 1U) + ((m >> 1) & 1U) + ((m >> 2) & 1U) + ((m >> 3) & 1U)); }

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

uint32_t Surge_EventWear(uint8_t type, uint16_t t_clip_us)
{
  return type == SURGE_T_SURGE ? wearFor(t_clip_us) : 0U;
}

/* Counters for one classified event (caller holds the critical section). Returns true if the
 * board wear level rose. Used by Surge_Process and by the boot replay. */
static bool countEvent(const SurgeEvent *e)
{
  uint8_t m = e->mask;
  if (e->type == SURGE_T_TEST || e->type == SURGE_T_COLLAPSED) return false;
  if (e->type == SURGE_T_MAINS_EDGE) { st.mains_edge++; return false; }
  if (e->type == SURGE_T_MEAS_FAULT) { st.meas_fault++; return false; }
  if (e->type == SURGE_T_CM_SUSPECT) st.cm_suspect++;
  else {
    for (unsigned int ch = 0; ch < SURGE_LINES; ch++) {
      if (!(m & (1U << ch)) || e->level == 0U) continue;
      if (e->type == SURGE_T_SURGE) st.surge[ch][e->level - 1U]++; else st.switching[ch][e->level - 1U]++;
    }
    if (e->type == SURGE_T_SURGE) st.total_surge++; else st.total_switching++;
  }
  uint32_t worst = 0U;
  for (unsigned int k = 0; k < SURGE_MOVS; k++) {
    if (e->mov_mask & (1U << k)) {
      if (e->level == 3U) st.mov_l3[k]++;
      if (e->level == 4U) st.mov_l4[k]++;
      uint32_t w = st.mov_wear_ppm[k] + e->wear_ppm;
      st.mov_wear_ppm[k] = w < st.mov_wear_ppm[k] ? UINT32_MAX : w;
    }
    if (st.mov_wear_ppm[k] > worst) worst = st.mov_wear_ppm[k];
  }
  uint8_t wear = worst >= WEAR_REPLACE_PPM ? SURGE_WEAR_REPLACE : worst >= WEAR_WARN_PPM ? SURGE_WEAR_WARN : SURGE_WEAR_OK;
  if (wear <= st.board_wear) return false;
  st.board_wear = wear;    /* latched (D5) */
  return true;
}

static void pushRecent(const SurgeEvent *e)
{
  recent[recentHead] = *e;
  recentHead = (recentHead + 1U) % SURGE_RECENT;
  if (recentCount < SURGE_RECENT) recentCount++;
}

/* Persist one event: chip 2 surge ring + a copy in the chip 1 event log (remote link, web). */
static void storeEvent(const SurgeEvent *e)
{
  Storage_SurgeAppend(e);
  int32_t a, b, c;
  Storage_PackSurge(e, &a, &b, &c);
  Storage_LogEvent(ST_EV_SURGE, a, b, c, 0);
}

static void logWear(void)
{
  uint32_t worst = 0U, k = 0U;
  for (unsigned int i = 0; i < SURGE_MOVS; i++) if (st.mov_wear_ppm[i] > worst) { worst = st.mov_wear_ppm[i]; k = i; }
  Storage_LogEvent(ST_EV_SURGE_WEAR, (int32_t)st.board_wear, (int32_t)worst, (int32_t)k, 0);
  (void)DebugLog_Printf("SURGE: board wear %s (%s %lu ppm)\r\n", Surge_WearName(st.board_wear), Surge_MovNames[k],
      (unsigned long)worst);
}

static uint16_t usOf(uint32_t samples, float fastHz)
{
  float us = (float)samples * 1e6f / fastHz;
  return us > 65535.0f ? 65535U : (uint16_t)(us + 0.5f);
}

void Surge_Process(const SurgeRaw *r, uint32_t now_seq, float fast_hz, uint8_t hint)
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
    ckMinor = true;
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
  if (r->flags & SURGE_RAW_CT_ONLY) e.cm_reason |= SURGE_CM_CT;
  if ((m & on) && (m & off)) e.cm_reason |= SURGE_CM_ON_OFF;
  if (r->flags & SURGE_RAW_DIAG) e.cm_reason |= SURGE_CM_DIAG;
  /* Switching wins: a relay that opens or closes disturbs ON and OFF lines (and the CT) at once.
   * Then the 0.13.2 filter (acquisition.c): a train repeating every half-cycle is a measurement
   * fault, and an event near the supply going away or coming back is a mains edge. */
  if (r->flags & SURGE_RAW_TEST) { e.type = SURGE_T_TEST; e.cm_reason = 0U; }
  else if (Surge_InSwitchWindow(e.up_ms)) { e.type = SURGE_T_SWITCHING; e.cm_reason = 0U; }   /* -5 ms: start-time error */
  else if (hint & SURGE_HINT_REPEAT) e.type = SURGE_T_MEAS_FAULT;
  else if (hint & SURGE_HINT_EDGE) e.type = SURGE_T_MAINS_EDGE;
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

  /* rate limit (design 7): per line (lowest line of the event, CT-only in its own bucket),
   * SURGE_RATE_PER_MIN stored events a minute; the rest are counted and summarized. Self-test
   * events are stored (so the whole chain detector -> flash -> event log -> remote can be
   * checked) but never counted and not rate limited. */
  bool test = e.type == SURGE_T_TEST, store = true;
  if (!test) {
    uint32_t minute = e.up_ms / 60000U;
    if (minute != rateMinute) { rateMinute = minute; memset(rateCount, 0, sizeof(rateCount)); }
    unsigned int b = SURGE_LINES;
    for (unsigned int ch = 0; ch < SURGE_LINES; ch++) if (m & (1U << ch)) { b = ch; break; }
    if (rateCount[b] >= SURGE_RATE_PER_MIN) {
      store = false;
      if (rateCollapsed < 0xFFFFU) rateCollapsed++;
      rateCollapsedMask |= m;
    } else rateCount[b]++;
  }

  taskENTER_CRITICAL();
  e.seq = store ? ++st.seq : 0U;
  bool wearChanged = countEvent(&e);
  if (!test && !store) st.collapsed++;
  st.last = e;
  st.has_last = true;
  if (store) pushRecent(&e);
  taskEXIT_CRITICAL();

  if (store) storeEvent(&e);
  if (!test) ckDirty = true;
  if (wearChanged) { ckNow = true; logWear(); }
  if (store)
    (void)DebugLog_Printf("SURGE: #%lu %s %s L%u lines %X on %X peak %u.%u V t_over %u us t_clip %u us cm %X movs %X +%lu ppm\r\n",
        (unsigned long)e.seq, Surge_TypeName(e.type), Surge_OriginName(e.origin), e.level, e.mask, e.on_mask,
        e.peak_dv / 10U, e.peak_dv % 10U, e.t_over_us, e.t_clip_us, e.cm_reason, e.mov_mask, (unsigned long)e.wear_ppm);
}

/* Summary record for the events the rate limit did not store (once the minute is over). */
static void flushCollapsed(void)
{
  if (rateCollapsed == 0U || (xTaskGetTickCount() * portTICK_PERIOD_MS) / 60000U == rateMinute) return;
  SurgeEvent e;
  memset(&e, 0, sizeof(e));
  e.type = SURGE_T_COLLAPSED;
  e.origin = SURGE_O_UNKNOWN;
  e.mask = rateCollapsedMask;
  e.collapsed = rateCollapsed;
  e.up_ms = rateMinute * 60000U;
  e.rtc_s = Boot_RtcSeconds();
  e.on_mask = onLines();
  rateCollapsed = 0U;
  rateCollapsedMask = 0U;
  taskENTER_CRITICAL();
  e.seq = ++st.seq;
  pushRecent(&e);
  taskEXIT_CRITICAL();
  storeEvent(&e);
  ckNow = true;
  (void)DebugLog_Printf("SURGE: #%lu collapsed %u events, lines %X\r\n", (unsigned long)e.seq, e.collapsed, e.mask);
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
  if (blind) ckMinor = true;
  flushCollapsed();
  if (ckAgeS < UINT32_MAX) ckAgeS++;
  if ((ckNow || (ckDirty && ckAgeS >= CK_MIN_GAP_S) || (ckMinor && ckAgeS >= CK_IDLE_GAP_S)) &&
      Storage_SurgeState() == ST_STATE_READY) {
    Storage_SurgeCheckpoint();
    ckNow = ckDirty = ckMinor = false;
    ckAgeS = 0U;
  }
}

void Surge_GetCounters(SurgeCounters *out)
{
  taskENTER_CRITICAL();
  out->last_seq = st.seq;
  memcpy(out->surge, st.surge, sizeof(out->surge));
  memcpy(out->switching, st.switching, sizeof(out->switching));
  out->total_surge = st.total_surge; out->total_switching = st.total_switching; out->cm_suspect = st.cm_suspect;
  out->ignored = st.ignored; out->lost = st.lost; out->collapsed = st.collapsed; out->blind_s = st.blind_s;
  memcpy(out->mov_l3, st.mov_l3, sizeof(out->mov_l3));
  memcpy(out->mov_l4, st.mov_l4, sizeof(out->mov_l4));
  memcpy(out->mov_wear_ppm, st.mov_wear_ppm, sizeof(out->mov_wear_ppm));
  out->board_wear = st.board_wear;
  out->ext_magic = SURGE_CK_EXT;
  out->mains_edge = st.mains_edge; out->meas_fault = st.meas_fault; out->clears = st.clears;
  taskEXIT_CRITICAL();
}

/* Boot: newest checkpoint, then the events stored after it (counted again), then the newest
 * events for /api/surge. Runs before the Acquisition starts (no concurrent writer of st). */
void Surge_Restore(void)
{
  st.store = (uint8_t)Storage_SurgeState();
  if (Storage_SurgeState() != ST_STATE_READY) {
    (void)DebugLog_Printf("SURGE: storage %s, counters in RAM only\r\n", Storage_StateName(Storage_SurgeState()));
    return;
  }
  static SurgeCounters c __attribute__((section(".ccmbss")));   /* 224 B, called once */
  uint32_t ckSeq = 0U;
  if (Storage_SurgeLoadCounters(&c, sizeof(c))) {
    ckSeq = c.last_seq;
    memcpy(st.surge, c.surge, sizeof(st.surge));
    memcpy(st.switching, c.switching, sizeof(st.switching));
    st.total_surge = c.total_surge; st.total_switching = c.total_switching; st.cm_suspect = c.cm_suspect;
    st.ignored = c.ignored; st.lost = c.lost; st.collapsed = c.collapsed; st.blind_s = c.blind_s;
    memcpy(st.mov_l3, c.mov_l3, sizeof(st.mov_l3));
    memcpy(st.mov_l4, c.mov_l4, sizeof(st.mov_l4));
    memcpy(st.mov_wear_ppm, c.mov_wear_ppm, sizeof(st.mov_wear_ppm));
    st.board_wear = (uint8_t)c.board_wear;
    if (c.ext_magic == SURGE_CK_EXT) { st.mains_edge = c.mains_edge; st.meas_fault = c.meas_fault; st.clears = c.clears; }
    st.restored = true;
  }
  uint32_t last = Storage_SurgeLastSeq(), replayed = 0U;
  st.seq = last > ckSeq ? last : ckSeq;
  /* replay seq ckSeq+1 .. last, newest first (counting is order-independent) */
  SurgeEvent e;
  for (uint32_t before = last + 1U; before > ckSeq + 1U; before--) {
    if (Storage_ReadSurgeBefore(before, &e, 1U) != 1U || e.seq <= ckSeq) break;
    (void)countEvent(&e);
    replayed++;
    if ((replayed & 63U) == 0U) Supervisor_Heartbeat();
  }
  /* newest events into the RAM list, oldest first */
  uint32_t n = last < SURGE_RECENT ? last : SURGE_RECENT;
  for (uint32_t i = n; i > 0U; i--)
    if (Storage_ReadSurgeBefore(last - i + 2U, &e, 1U) == 1U) { pushRecent(&e); st.last = e; st.has_last = true; }
  if (replayed) ckNow = true;                     /* fold the replayed events into a checkpoint */
  (void)DebugLog_Printf("SURGE: restored seq %lu (checkpoint %lu, replayed %lu), surge %lu, switching %lu, cm %lu, wear %s\r\n",
      (unsigned long)st.seq, (unsigned long)ckSeq, (unsigned long)replayed, (unsigned long)st.total_surge,
      (unsigned long)st.total_switching, (unsigned long)st.cm_suspect, Surge_WearName(st.board_wear));
}

bool Surge_Clear(void)
{
  if (Storage_SurgeState() != ST_STATE_READY) return false;
  taskENTER_CRITICAL();
  uint32_t worst = 0U, before = st.total_surge, seq = st.seq;
  for (unsigned int k = 0; k < SURGE_MOVS; k++) if (st.mov_wear_ppm[k] > worst) worst = st.mov_wear_ppm[k];
  uint8_t wear = st.board_wear;
  memset(st.surge, 0, sizeof(st.surge));
  memset(st.switching, 0, sizeof(st.switching));
  st.total_surge = st.total_switching = st.cm_suspect = st.ignored = st.lost = st.collapsed = 0U;
  st.mains_edge = st.meas_fault = 0U;
  st.blind_s = 0U;
  memset(st.mov_l3, 0, sizeof(st.mov_l3));
  memset(st.mov_l4, 0, sizeof(st.mov_l4));
  memset(st.mov_wear_ppm, 0, sizeof(st.mov_wear_ppm));
  st.board_wear = SURGE_WEAR_OK;
  st.clears++;
  taskEXIT_CRITICAL();
  /* checkpoint now: its last_seq = the current seq, so the boot replay never counts the old events again */
  Storage_SurgeCheckpoint();
  ckNow = true;                                   /* again from Surge_Second if the queue was busy */
  Storage_LogEvent(ST_EV_SURGE_CLEAR, (int32_t)wear, (int32_t)worst, (int32_t)before, (int32_t)seq);
  (void)DebugLog_Printf("SURGE: counters cleared by serial CLRSURGE (was wear %s, worst %lu ppm, %lu surges, seq %lu)\r\n",
      Surge_WearName(wear), (unsigned long)worst, (unsigned long)before, (unsigned long)seq);
  return true;
}

void Surge_NoteLost(uint32_t n)
{
  taskENTER_CRITICAL();
  st.lost += n;
  taskEXIT_CRITICAL();
  ckMinor = true;
}

void Surge_NoteCtDip(void)
{
  taskENTER_CRITICAL();
  st.ignored++;
  taskEXIT_CRITICAL();
  ckMinor = true;
  (void)DebugLog_Printf("SURGE: ignored CT spike at an AC dip\r\n");
}

void Surge_GetStatus(SurgeStatus *out)
{
  taskENTER_CRITICAL();
  *out = st;
  taskEXIT_CRITICAL();
  out->store = (uint8_t)Storage_SurgeState();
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
  return t == SURGE_T_SWITCHING ? "switching" : t == SURGE_T_CM_SUSPECT ? "cm_suspect" : t == SURGE_T_TEST ? "test" :
         t == SURGE_T_COLLAPSED ? "collapsed" : t == SURGE_T_MAINS_EDGE ? "mains_edge" :
         t == SURGE_T_MEAS_FAULT ? "meas_fault" : "surge";

}
const char *Surge_OriginName(uint8_t o)
{
  return o == SURGE_O_INCOMING ? "incoming" : o == SURGE_O_LOAD_SIDE ? "load_side" : "unknown";
}
const char *Surge_WearName(uint8_t w)
{
  return w == SURGE_WEAR_REPLACE ? "REPLACE_BOARD" : w == SURGE_WEAR_WARN ? "WARN" : "OK";
}
