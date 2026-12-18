#include "storage.h"
#include "surge.h"
#include "w25q128.h"
#include "boot.h"
#include "debug_log.h"
#include "supervisor.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "cmsis_os2.h"
#include <stddef.h>
#include <string.h>

#define CHIP            W25Q128_CHIP_1
#define SECTOR          W25Q128_SECTOR_SIZE
#define CFG_A           0x000000UL
#define CFG_B           0x001000UL
#define SUPER           0x002000UL
#define ENERGY_BASE     0x010000UL
#define ENERGY_SIZE     0x010000UL
#define EVENT_BASE_V1   0x020000UL        /* layout 1 event log; reserved (left as is) after migration */
#define EVENT_SIZE_V1   0x100000UL
#define HIST_BASE       0x120000UL
#define HIST_SIZE       0x400000UL
#define EVENT_BASE      0x520000UL        /* layout 2 event log, 131,072 records */
#define EVENT_SIZE      0x400000UL
#define HOURLY_BASE     0x920000UL        /* layout 2: hourly PQ history, 65,536 hours (~7.5 years, 0.12.3) */
#define HOURLY_SIZE     0x200000UL
#define SUPER_MAGIC     0x54535353UL      /* "SSST" */
#define LAYOUT_VERSION  2U
#define CFG_MAGIC       0x47464353UL      /* "SCFG" */
#define BLANK32         0xFFFFFFFFUL
/* surge partition on chip 2 (design 7.1) */
#define SG_CHIP         W25Q128_CHIP_2
#define SG_SUPER        0x300000UL
#define SG_CK_BASE      0x301000UL
#define SG_CK_SIZE      0x010000UL
#define SG_EV_BASE      0x320000UL
#define SG_EV_SIZE      0x100000UL
#define SG_END          0x420000UL
#define SG_MAGIC        0x47535353UL      /* "SSSG" */
#define SG_VERSION      1U
#define QUEUE_LEN       24U

/* ---- CRC-32 (IEEE, nibble table) ----------------------------------------- */
static uint32_t crc32(const void *data, size_t len)
{
  static const uint32_t t[16] = {
    0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
    0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C };
  const uint8_t *p = data;
  uint32_t c = 0xFFFFFFFFU;
  while (len--) { c ^= *p++; c = (c >> 4) ^ t[c & 15U]; c = (c >> 4) ^ t[c & 15U]; }
  return ~c;
}

/* ---- on-flash records ----------------------------------------------------- */
typedef struct { uint32_t seq; uint32_t rtc_s; uint32_t uptime_s; uint16_t type; uint16_t rsv;
                 int32_t a, b, c; uint32_t crc; } EventRec;                     /* 32 B; d dropped */
typedef struct { uint32_t seq; uint32_t rtc_s; HistEntry e; uint16_t rsv; uint32_t crc; } HistRec;  /* 32 B */
typedef struct { uint32_t seq; uint32_t rsv; uint64_t uwh; uint32_t rsv2[3]; uint32_t crc; } EnergyRec; /* 32 B */
typedef struct { uint32_t magic; uint32_t seq; uint8_t amc; uint8_t rsv; int16_t ctph; uint32_t rsv2[3]; uint32_t crc; } CfgRec; /* 28 B */
typedef struct { uint32_t magic; uint32_t version; uint32_t rsv[5]; uint32_t crc; } SuperRec;         /* 32 B */
/* Config v2 (remote link settings). v1 records (CFG_MAGIC) are still read; the next write is v2. */
/* dis (0.14.0, was a reserved zero byte): bit0..3 = channel DISABLED, so 0 (every older record) = all enabled. */
typedef struct { uint32_t magic; uint32_t seq; uint8_t amc; uint8_t dis; int16_t ctph;
                 uint8_t r_en, r_first, r_last, r_gap, r_max, r_int; uint16_t r_port; uint32_t r_fixed;
                 char r_key[68]; uint32_t rsv2[2]; uint32_t crc; } CfgRec2;                      /* 104 B */
#define CFG2_MAGIC      0x32464353UL      /* "SCF2" */
_Static_assert(sizeof(CfgRec2) == 104, "CfgRec2 size");

/* surge partition records */
typedef struct { uint32_t seq; uint32_t rtc_s; uint32_t up_ms;
                 uint8_t type, origin, level, mask, negative, on, movs, cm;
                 uint16_t peak_dv, t_over_us, t_clip_us, collapsed; uint32_t crc; } SgEvRec;   /* 32 B */
typedef struct { uint32_t seq; SurgeCounters c; uint8_t pad[256 - 8 - sizeof(SurgeCounters)];
                 uint32_t crc; } SgCkRec;                                                      /* 256 B */
_Static_assert(sizeof(SgEvRec) == 32, "SgEvRec size");
_Static_assert(sizeof(SgCkRec) == 256, "SgCkRec size");
_Static_assert(sizeof(EventRec) == 32, "EventRec size");
_Static_assert(sizeof(HistRec) == 32, "HistRec size");
_Static_assert(sizeof(SuperRec) == 32, "SuperRec size");
_Static_assert(sizeof(EnergyRec) == 32, "EnergyRec size");

/* ---- generic ring of fixed-size records ----------------------------------- */
typedef struct {
  uint32_t base, size, rec;      /* rec divides 256 */
  uint32_t pos;                  /* next write address */
  uint32_t seq;                  /* last written sequence (0 = none) */
  uint32_t count;                /* valid records (approximate after wrap: full sectors) */
  W25Q128_Chip chip;             /* 0 = chip 1 */
} Ring;

static Ring evRing = { EVENT_BASE, EVENT_SIZE, sizeof(EventRec), 0, 0, 0 };
static Ring hiRing = { HIST_BASE, HIST_SIZE, sizeof(HistRec), 0, 0, 0 };
static Ring enRing = { ENERGY_BASE, ENERGY_SIZE, sizeof(EnergyRec), 0, 0, 0 };
static Ring hoRing = { HOURLY_BASE, HOURLY_SIZE, sizeof(HistRec), 0, 0, 0 };
static Ring sgEvRing = { SG_EV_BASE, SG_EV_SIZE, sizeof(SgEvRec), 0, 0, 0, SG_CHIP };
static Ring sgCkRing = { SG_CK_BASE, SG_CK_SIZE, sizeof(SgCkRec), 0, 0, 0, SG_CHIP };

static uint8_t rbuf[SECTOR] __attribute__((section(".ccmbss")));   /* storage task / init only */
static uint8_t wbuf[256];                                            /* program source (SRAM) */

static void beat(void);

static bool recValid(const uint8_t *r, uint32_t rec)
{
  uint32_t seq, crc;
  memcpy(&seq, r, 4);
  if (seq == BLANK32 || seq == 0U) return false;
  uint32_t crcOff = rec - 4U;                    /* every record: CRC-32 in the last word */
  memcpy(&crc, r + crcOff, 4);
  return crc32(r, crcOff) == crc;
}

static uint32_t recSeq(const uint8_t *r) { uint32_t s; memcpy(&s, r, 4); return s; }

/* Mount: find the newest record by reading the first record of every sector, then scan
 * the newest sector. */
static bool ringMount(Ring *g)
{
  uint32_t bestSeq = 0, bestSec = BLANK32, sectors = g->size / SECTOR, validSectors = 0;
  uint8_t *r = rbuf;                             /* first record of each sector (up to 256 B) */
  for (uint32_t s = 0; s < sectors; s++) {
    if (W25Q128_Read(g->chip, g->base + s * SECTOR, r, g->rec) != W25Q128_OK) return false;
    if (recValid(r, g->rec)) {
      validSectors++;
      if (recSeq(r) > bestSeq) { bestSeq = recSeq(r); bestSec = s; }
    }
    if ((s & 63U) == 0U) beat();
  }
  if (bestSec == BLANK32) { g->pos = g->base; g->seq = 0; g->count = 0; return true; }
  uint32_t secAddr = g->base + bestSec * SECTOR;
  if (W25Q128_Read(g->chip, secAddr, rbuf, SECTOR) != W25Q128_OK) return false;
  uint32_t perSec = SECTOR / g->rec, k = 0;
  while (k < perSec && recValid(&rbuf[k * g->rec], g->rec) && recSeq(&rbuf[k * g->rec]) >= bestSeq) {
    g->seq = recSeq(&rbuf[k * g->rec]); k++;
  }
  g->pos = secAddr + k * g->rec;
  if (g->pos >= g->base + g->size) g->pos = g->base;
  g->count = (validSectors - 1U) * perSec + k;
  return true;
}

static bool ringAppend(Ring *g, const void *data)
{
  if ((g->pos % SECTOR) == 0U) {
    if (W25Q128_EraseSector(g->chip, g->pos) != W25Q128_OK) return false;
    uint32_t perSec = SECTOR / g->rec;
    if (g->count >= g->size / g->rec - perSec) g->count -= perSec;   /* oldest sector reused */
  }
  memcpy(wbuf, data, g->rec);
  if (W25Q128_ProgramPage(g->chip, g->pos, wbuf, g->rec) != W25Q128_OK) return false;
  uint8_t v[32];
  for (uint32_t off = 0; off < g->rec; off += sizeof(v)) {
    uint32_t n = g->rec - off < sizeof(v) ? g->rec - off : sizeof(v);
    if (W25Q128_Read(g->chip, g->pos + off, v, n) != W25Q128_OK || memcmp(v, (const uint8_t *)data + off, n) != 0) return false;
  }
  memcpy(&g->seq, data, 4);
  g->pos += g->rec;
  if (g->pos >= g->base + g->size) g->pos = g->base;
  g->count++;
  return true;
}

/* ---- state ---------------------------------------------------------------- */
typedef enum { Q_EVENT, Q_MINUTE, Q_ENERGY, Q_CONFIG, Q_FORMAT, Q_SURGE, Q_SURGE_CK, Q_HOUR, Q_CHMASK } QKind;
typedef struct {
  uint8_t kind;
  union {
    EventRec ev;
    SurgeEvent sg;
    HistRec hi;
    uint64_t uwh;
    StConfig cfg;
    uint8_t chmask;
  } u;
} QItem;

static QueueHandle_t queue;
static StaticQueue_t queueStorage;
static uint8_t queueBuf[QUEUE_LEN * sizeof(QItem)] __attribute__((section(".ccmbss")));
static SemaphoreHandle_t lock;          /* ring metadata + flash readers vs writer */
static StaticSemaphore_t lockStorage;
static TaskHandle_t task;
static StaticTask_t tcb;
static StackType_t stack[512] __attribute__((section(".ccmram")));

static volatile StState state = ST_STATE_INIT;
static StConfig config = { .seq = 0, .amc_fitted = 0xFF, .ch_enabled = 0x0F, .ct_phase_cdeg = 0,
  .remote = { .enabled = 1, .ip_first = 10, .ip_last = 20, .min_gap_s = 5, .max_per_min = 10, .interval_s = 1, .port = 9001 } };
static uint32_t cfgSlotNext = CFG_A;
static uint64_t restoredUwh, savedUwh;
static volatile uint32_t dropped, writeErrors;
static volatile uint32_t layout;                  /* superblock layout found at boot / after migration */
static volatile StState sgState = ST_STATE_INIT;
static volatile uint32_t sgWriteErrors;
static volatile bool sgCkQueued;

/* Watchdog: long flash work calls this from the default task (boot) or the storage task. */
static void beat(void)
{
  if (task != NULL && xTaskGetCurrentTaskHandle() == task) Supervisor_TaskHeartbeat(SUP_TASK_STORAGE);
  else Supervisor_Heartbeat();
}

static bool readable(void) { return state == ST_STATE_READY || state == ST_STATE_MIGRATING; }

const char *Storage_StateName(StState s)
{
  switch (s) {
    case ST_STATE_READY: return "READY";
    case ST_STATE_MIGRATING: return "MIGRATING";
    case ST_STATE_UNFORMATTED: return "UNFORMATTED";
    case ST_STATE_FAULT: return "FAULT";
    default: return "INIT";
  }
}

void Storage_RemoteDefaults(StRemoteConfig *r)
{
  memset(r, 0, sizeof(*r));
  r->enabled = 1U; r->ip_first = 10U; r->ip_last = 20U; r->port = 9001U;
  r->interval_s = 1U; r->min_gap_s = 5U; r->max_per_min = 10U;
}

static void setDefaults(StConfig *c)
{
  memset(c, 0, sizeof(*c));
  c->amc_fitted = 0xFFU;
  c->ch_enabled = 0x0FU;          /* missing or unreadable config: every channel enabled */
  Storage_RemoteDefaults(&c->remote);
}

/* Reads a v2 or v1 config record into *out (v1: remote defaults). */
static bool readCfg(uint32_t addr, StConfig *out)
{
  CfgRec2 c;
  if (W25Q128_Read(CHIP, addr, &c, sizeof(c)) != W25Q128_OK || c.seq == BLANK32) return false;
  setDefaults(out);
  if (c.magic == CFG2_MAGIC && crc32(&c, offsetof(CfgRec2, crc)) == c.crc) {
    out->seq = c.seq; out->amc_fitted = c.amc; out->ct_phase_cdeg = c.ctph;
    out->ch_enabled = (uint8_t)(~c.dis & 0x0FU);
    StRemoteConfig *r = &out->remote;
    r->enabled = c.r_en; r->ip_first = c.r_first; r->ip_last = c.r_last; r->min_gap_s = c.r_gap;
    r->max_per_min = c.r_max; r->interval_s = c.r_int; r->port = c.r_port; r->fixed_ip = c.r_fixed;
    memcpy(r->key, c.r_key, ST_REMOTE_KEY_MAX);
    r->key[ST_REMOTE_KEY_MAX] = '\0';
    return true;
  }
  const CfgRec *v1 = (const CfgRec *)(const void *)&c;
  if (v1->magic == CFG_MAGIC && crc32(v1, offsetof(CfgRec, crc)) == v1->crc) {
    out->seq = v1->seq; out->amc_fitted = v1->amc; out->ct_phase_cdeg = v1->ctph;
    return true;
  }
  return false;
}

static void loadConfig(void)
{
  static StConfig a, b;            /* static: ~100 B each, called once from the default task */
  bool va = readCfg(CFG_A, &a), vb = readCfg(CFG_B, &b);
  const StConfig *best = NULL;
  if (va && (!vb || a.seq > b.seq)) { best = &a; cfgSlotNext = CFG_B; }
  else if (vb) { best = &b; cfgSlotNext = CFG_A; }
  if (best) { taskENTER_CRITICAL(); config = *best; taskEXIT_CRITICAL(); }
}

/* in: settings to write; chEnabled: channel enable mask (Q_CHMASK changes it, Q_CONFIG keeps it). */
static bool writeConfig(const StConfig *in, uint8_t chEnabled)
{
  static CfgRec2 c;
  static StConfig v;
  memset(&c, 0, sizeof(c));
  c.magic = CFG2_MAGIC; c.seq = config.seq + 1U; c.amc = in->amc_fitted; c.ctph = in->ct_phase_cdeg;
  c.dis = (uint8_t)(~chEnabled & 0x0FU);
  const StRemoteConfig *r = &in->remote;
  c.r_en = r->enabled; c.r_first = r->ip_first; c.r_last = r->ip_last; c.r_gap = r->min_gap_s;
  c.r_max = r->max_per_min; c.r_int = r->interval_s; c.r_port = r->port; c.r_fixed = r->fixed_ip;
  memcpy(c.r_key, r->key, ST_REMOTE_KEY_MAX);
  c.crc = crc32(&c, offsetof(CfgRec2, crc));
  if (W25Q128_EraseSector(CHIP, cfgSlotNext) != W25Q128_OK) return false;
  memcpy(wbuf, &c, sizeof(c));
  if (W25Q128_ProgramPage(CHIP, cfgSlotNext, wbuf, sizeof(c)) != W25Q128_OK) return false;
  if (!readCfg(cfgSlotNext, &v) || v.seq != c.seq) return false;
  taskENTER_CRITICAL(); config = v; taskEXIT_CRITICAL();
  cfgSlotNext = cfgSlotNext == CFG_A ? CFG_B : CFG_A;
  return true;
}

static void loadEnergy(void)
{
  if (enRing.seq == 0U) return;
  uint32_t last = enRing.pos == enRing.base ? enRing.base + enRing.size - enRing.rec : enRing.pos - enRing.rec;
  uint8_t r[32];
  if (W25Q128_Read(CHIP, last, r, enRing.rec) == W25Q128_OK && recValid(r, enRing.rec)) {
    EnergyRec e; memcpy(&e, r, sizeof(e));
    restoredUwh = savedUwh = e.uwh;
  }
}

static bool writeSuper(void)
{
  SuperRec s;
  memset(&s, 0xFF, sizeof(s));
  s.magic = SUPER_MAGIC; s.version = LAYOUT_VERSION;
  s.crc = crc32(&s, offsetof(SuperRec, crc));
  if (W25Q128_EraseSector(CHIP, SUPER) != W25Q128_OK) return false;
  memcpy(wbuf, &s, sizeof(s));
  if (W25Q128_ProgramPage(CHIP, SUPER, wbuf, sizeof(s)) != W25Q128_OK) return false;
  SuperRec v;
  if (W25Q128_Read(CHIP, SUPER, &v, sizeof(v)) != W25Q128_OK || memcmp(&v, &s, sizeof(s)) != 0) return false;
  layout = LAYOUT_VERSION;
  (void)DebugLog_Printf("STORAGE: superblock written (layout %u)\r\n", LAYOUT_VERSION);
  return true;
}

/* Every partition of layouts 1 and 2 (the surge partition is on chip 2 and never touched). */
static const uint32_t partitions[][2] = { { CFG_A, 3U * SECTOR }, { ENERGY_BASE, ENERGY_SIZE }, { EVENT_BASE_V1, EVENT_SIZE_V1 },
                                          { HIST_BASE, HIST_SIZE }, { EVENT_BASE, EVENT_SIZE }, { HOURLY_BASE, HOURLY_SIZE } };
#define PARTITIONS (sizeof(partitions) / sizeof(partitions[0]))

typedef enum { FMT_FAIL = 0, FMT_OK, FMT_MIGRATE } FmtResult;

/* Superblock layout 2 -> OK; layout 1 -> MIGRATE (event log to 0x520000, design 7.2). Absent and
 * every partition sector starts blank -> write it. Otherwise foreign data: stay UNFORMATTED
 * (never erase what we did not write). forceFormat (serial STFORMAT): 64 KiB block erase. */
static FmtResult checkFormat(bool forceFormat)
{
  SuperRec s;
  if (W25Q128_Read(CHIP, SUPER, &s, sizeof(s)) != W25Q128_OK) return FMT_FAIL;
  bool valid = s.magic == SUPER_MAGIC && crc32(&s, offsetof(SuperRec, crc)) == s.crc;
  if (!forceFormat && valid && s.version == LAYOUT_VERSION) { layout = s.version; return FMT_OK; }
  if (!forceFormat && valid && s.version == 1U) { layout = 1U; return FMT_MIGRATE; }
  if (!forceFormat) {
    uint8_t r[32];
    for (unsigned int i = 0; i < PARTITIONS; i++) {
      for (uint32_t a = partitions[i][0]; a < partitions[i][0] + partitions[i][1]; a += SECTOR) {
        if (W25Q128_Read(CHIP, a, r, sizeof(r)) != W25Q128_OK) return FMT_FAIL;
        for (unsigned int k = 0; k < sizeof(r); k++) if (r[k] != 0xFFU) {
          (void)DebugLog_Printf("STORAGE: foreign data at 0x%06lX, writes disabled (serial STFORMAT erases)\r\n", (unsigned long)a);
          state = ST_STATE_UNFORMATTED;
          return FMT_FAIL;
        }
        if (((a / SECTOR) & 63U) == 0U) beat();
      }
    }
  } else {
    (void)DebugLog_Printf("STORAGE: formatting chip 1 partitions\r\n");
    for (unsigned int i = 0; i < PARTITIONS; i++) {
      uint32_t a = partitions[i][0], end = a + partitions[i][1];
      while (a < end) {
        bool block = (a % 0x10000UL) == 0U && end - a >= 0x10000UL;
        if ((block ? W25Q128_EraseBlock64(CHIP, a) : W25Q128_EraseSector(CHIP, a)) != W25Q128_OK) return FMT_FAIL;
        a += block ? 0x10000UL : SECTOR;
        beat();
      }
    }
  }
  return writeSuper() ? FMT_OK : FMT_FAIL;
}

/* Layout 1 -> 2 (design 7.2), storage task, state MIGRATING: copy the event log sector by
 * sector (oldest first, raw: records carry their own CRC) from 0x020000 to 0x520000, verify,
 * then write the layout 2 superblock as the last step. A power cut before that leaves layout 1
 * intact and the next boot starts again. New requests wait in the queue meanwhile. */
static bool migrate(void)
{
  const uint32_t sectors = EVENT_SIZE_V1 / SECTOR, oldSeq = evRing.seq;
  uint8_t first[32];
  uint32_t oldest = 0, minSeq = BLANK32, copied = 0;
  TickType_t t0 = xTaskGetTickCount();
  (void)DebugLog_Printf("STORAGE: migrating to layout 2 (event log %lu records, seq %lu)\r\n",
      (unsigned long)evRing.count, (unsigned long)oldSeq);
  for (uint32_t s = 0; s < sectors; s++) {
    if (W25Q128_Read(CHIP, EVENT_BASE_V1 + s * SECTOR, first, sizeof(first)) != W25Q128_OK) return false;
    if (recValid(first, sizeof(EventRec)) && recSeq(first) < minSeq) { minSeq = recSeq(first); oldest = s; }
    if ((s & 63U) == 0U) beat();
  }
  for (uint32_t i = 0; i < sectors && minSeq != BLANK32; i++) {
    uint32_t src = EVENT_BASE_V1 + ((oldest + i) % sectors) * SECTOR, dst = EVENT_BASE + copied * SECTOR;
    if (W25Q128_Read(CHIP, src, rbuf, SECTOR) != W25Q128_OK) return false;
    if (!recValid(rbuf, sizeof(EventRec))) continue;
    if (W25Q128_EraseSector(CHIP, dst) != W25Q128_OK) return false;
    for (uint32_t p = 0; p < SECTOR; p += 256U) {
      bool blank = true;
      for (uint32_t k = 0; k < 256U && blank; k++) blank = rbuf[p + k] == 0xFFU;
      if (blank) continue;
      memcpy(wbuf, &rbuf[p], 256U);
      if (W25Q128_ProgramPage(CHIP, dst + p, wbuf, 256U) != W25Q128_OK) return false;
    }
    uint8_t v[32];
    for (uint32_t off = 0; off < SECTOR; off += sizeof(v))
      if (W25Q128_Read(CHIP, dst + off, v, sizeof(v)) != W25Q128_OK || memcmp(v, &rbuf[off], sizeof(v)) != 0) {
        (void)DebugLog_Printf("STORAGE: migration verify failed at 0x%06lX\r\n", (unsigned long)(dst + off));
        return false;
      }
    copied++;
    beat();
  }
  /* the hourly partition is new in layout 2: make sure it holds nothing old */
  for (uint32_t a = HOURLY_BASE; a < HOURLY_BASE + HOURLY_SIZE; a += SECTOR) {
    if (W25Q128_Read(CHIP, a, first, sizeof(first)) != W25Q128_OK) return false;
    for (unsigned int k = 0; k < sizeof(first); k++)
      if (first[k] != 0xFFU) { if (W25Q128_EraseSector(CHIP, a) != W25Q128_OK) return false; break; }
    if (((a / SECTOR) & 63U) == 0U) beat();
  }
  /* the sector after the copy must be blank: the ring continues there */
  if (copied < EVENT_SIZE / SECTOR) {
    uint32_t next = EVENT_BASE + copied * SECTOR;
    if (W25Q128_Read(CHIP, next, first, sizeof(first)) != W25Q128_OK) return false;
    for (unsigned int k = 0; k < sizeof(first); k++)
      if (first[k] != 0xFFU) { if (W25Q128_EraseSector(CHIP, next) != W25Q128_OK) return false; break; }
  }
  xSemaphoreTake(lock, portMAX_DELAY);
  Ring nr = { EVENT_BASE, EVENT_SIZE, sizeof(EventRec), 0, 0, 0, CHIP };
  bool ok = ringMount(&nr) && nr.seq == oldSeq && writeSuper() && ringMount(&hoRing);
  if (ok) evRing = nr;
  xSemaphoreGive(lock);
  if (!ok) { (void)DebugLog_Printf("STORAGE: migration check failed (seq %lu -> %lu)\r\n", (unsigned long)oldSeq, (unsigned long)nr.seq); return false; }
  (void)DebugLog_Printf("STORAGE: migrated to layout 2: %lu sectors, events %lu (seq %lu), %lu ms\r\n", (unsigned long)copied,
      (unsigned long)evRing.count, (unsigned long)evRing.seq, (unsigned long)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS));
  return true;
}

/* Surge partition: superblock present -> mount. Absent and the whole partition blank (first
 * 32 bytes of every sector) -> write it. Anything else: UNFORMATTED, never written. Not
 * touched by STFORMAT. */
static void sgInit(void)
{
  uint8_t id[3];
  if (W25Q128_ReadId(SG_CHIP, id) != W25Q128_OK || id[0] != 0xEFU) { sgState = ST_STATE_FAULT; return; }
  SuperRec s;
  if (W25Q128_Read(SG_CHIP, SG_SUPER, &s, sizeof(s)) != W25Q128_OK) { sgState = ST_STATE_FAULT; return; }
  bool ok = s.magic == SG_MAGIC && s.version == SG_VERSION && crc32(&s, offsetof(SuperRec, crc)) == s.crc;
  if (!ok) {
    uint8_t r[32];
    for (uint32_t a = SG_SUPER; a < SG_END; a += SECTOR) {
      if (W25Q128_Read(SG_CHIP, a, r, sizeof(r)) != W25Q128_OK) { sgState = ST_STATE_FAULT; return; }
      for (unsigned int k = 0; k < sizeof(r); k++) if (r[k] != 0xFFU) {
        (void)DebugLog_Printf("STORAGE: surge partition (chip 2) has foreign data at 0x%06lX, not used\r\n", (unsigned long)a);
        sgState = ST_STATE_UNFORMATTED;
        return;
      }
      if (((a / SECTOR) & 63U) == 0U) Supervisor_Heartbeat();
    }
    memset(&s, 0xFF, sizeof(s));
    s.magic = SG_MAGIC; s.version = SG_VERSION;
    s.crc = crc32(&s, offsetof(SuperRec, crc));
    memcpy(wbuf, &s, sizeof(s));
    if (W25Q128_EraseSector(SG_CHIP, SG_SUPER) != W25Q128_OK ||
        W25Q128_ProgramPage(SG_CHIP, SG_SUPER, wbuf, sizeof(s)) != W25Q128_OK) { sgState = ST_STATE_FAULT; return; }
    (void)DebugLog_Printf("STORAGE: surge partition created (chip 2)\r\n");
  }
  if (!ringMount(&sgEvRing) || !ringMount(&sgCkRing)) { sgState = ST_STATE_FAULT; return; }
  sgState = ST_STATE_READY;
  (void)DebugLog_Printf("STORAGE: surge ready, events %lu (seq %lu), checkpoint seq %lu\r\n",
      (unsigned long)sgEvRing.count, (unsigned long)sgEvRing.seq, (unsigned long)sgCkRing.seq);
}

static bool sgWriteCheckpoint(void)
{
  SgCkRec *k = (SgCkRec *)(void *)rbuf;          /* storage task scratch */
  memset(k, 0xFF, sizeof(*k));
  Surge_GetCounters(&k->c);
  k->seq = sgCkRing.seq + 1U;
  k->crc = crc32(k, offsetof(SgCkRec, crc));
  return ringAppend(&sgCkRing, k);
}

static bool mountAll(void)
{
  return ringMount(&evRing) && ringMount(&hiRing) && ringMount(&enRing) && (layout < 2U || ringMount(&hoRing));
}

bool Storage_Init(void)
{
  lock = xSemaphoreCreateMutexStatic(&lockStorage);
  queue = xQueueCreateStatic(QUEUE_LEN, sizeof(QItem), queueBuf, &queueStorage);
  if (lock == NULL || queue == NULL) { state = ST_STATE_FAULT; return false; }
  sgInit();                         /* chip 2, independent of chip 1 */
  uint8_t id[3];
  if (W25Q128_ReadId(CHIP, id) != W25Q128_OK || id[0] != 0xEFU) { state = ST_STATE_FAULT; return false; }
  FmtResult f = checkFormat(false);
  if (f == FMT_FAIL) {
    if (state != ST_STATE_UNFORMATTED) state = ST_STATE_FAULT;
    return false;
  }
  loadConfig();
  if (f == FMT_MIGRATE) { evRing.base = EVENT_BASE_V1; evRing.size = EVENT_SIZE_V1; }   /* read the old log until migrated */
  if (!mountAll()) { state = ST_STATE_FAULT; return false; }
  loadEnergy();
  state = f == FMT_MIGRATE ? ST_STATE_MIGRATING : ST_STATE_READY;
  (void)DebugLog_Printf("STORAGE: %s, layout %lu, events %lu (seq %lu), history %lu, energy %lu mWh, config seq %lu\r\n",
      f == FMT_MIGRATE ? "migration pending" : "ready", (unsigned long)layout,
      (unsigned long)evRing.count, (unsigned long)evRing.seq, (unsigned long)hiRing.count,
      (unsigned long)(restoredUwh / 1000U), (unsigned long)config.seq);
  return true;
}

static void handleSurge(QItem *q)
{
  bool ok;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (q->kind == Q_SURGE) {
    const SurgeEvent *e = &q->u.sg;
    SgEvRec r;
    r.seq = e->seq; r.rtc_s = e->rtc_s; r.up_ms = e->up_ms;
    r.type = e->type; r.origin = e->origin; r.level = e->level; r.mask = e->mask; r.negative = e->negative;
    r.on = e->on_mask; r.movs = e->mov_mask; r.cm = e->cm_reason;
    r.peak_dv = e->peak_dv; r.t_over_us = e->t_over_us; r.t_clip_us = e->t_clip_us; r.collapsed = e->collapsed;
    r.crc = crc32(&r, offsetof(SgEvRec, crc));
    ok = r.seq > sgEvRing.seq && ringAppend(&sgEvRing, &r);
  } else {
    sgCkQueued = false;
    ok = sgWriteCheckpoint();
  }
  xSemaphoreGive(lock);
  if (!ok) {
    sgWriteErrors++;
    (void)DebugLog_Printf("STORAGE: surge write failed (kind %u)\r\n", q->kind);
    if (sgWriteErrors >= 5U) sgState = ST_STATE_FAULT;
  }
}

static void handle(QItem *q)
{
  if (q->kind == Q_SURGE || q->kind == Q_SURGE_CK) { handleSurge(q); return; }
  bool ok = true;
  xSemaphoreTake(lock, portMAX_DELAY);
  switch (q->kind) {
    case Q_EVENT:
      q->u.ev.seq = evRing.seq + 1U; q->u.ev.crc = crc32(&q->u.ev, offsetof(EventRec, crc));
      ok = ringAppend(&evRing, &q->u.ev); break;
    case Q_MINUTE:
      q->u.hi.seq = hiRing.seq + 1U; q->u.hi.crc = crc32(&q->u.hi, offsetof(HistRec, crc));
      ok = ringAppend(&hiRing, &q->u.hi); break;
    case Q_HOUR:
      if (layout < 2U) break;                    /* migration failed: nowhere to put it */
      q->u.hi.seq = hoRing.seq + 1U; q->u.hi.crc = crc32(&q->u.hi, offsetof(HistRec, crc));
      ok = ringAppend(&hoRing, &q->u.hi); break;
    case Q_ENERGY: {
      EnergyRec e; memset(&e, 0xFF, sizeof(e));
      e.seq = enRing.seq + 1U; e.rsv = 0; e.uwh = q->u.uwh;
      e.crc = crc32(&e, offsetof(EnergyRec, crc));
      ok = ringAppend(&enRing, &e);
      if (ok) savedUwh = q->u.uwh;
      break;
    }
    case Q_CONFIG:
      ok = writeConfig(&q->u.cfg, config.ch_enabled); break;   /* only Q_CHMASK changes the channel mask */
    case Q_CHMASK:
      ok = writeConfig(&config, q->u.chmask); break;            /* storage task is the only writer of config */
    case Q_FORMAT:
      evRing.base = EVENT_BASE; evRing.size = EVENT_SIZE;
      ok = checkFormat(true) == FMT_OK && mountAll();
      if (ok) { taskENTER_CRITICAL(); setDefaults(&config); taskEXIT_CRITICAL(); cfgSlotNext = CFG_A; restoredUwh = savedUwh = 0; state = ST_STATE_READY; }
      break;
  }
  xSemaphoreGive(lock);
  if (!ok) {
    writeErrors++;
    (void)DebugLog_Printf("STORAGE: write failed (kind %u)\r\n", q->kind);
    if (writeErrors >= 5U) state = ST_STATE_FAULT;
  }
}

static void storageTask(void *arg)
{
  (void)arg;
  QItem q;
  if (state == ST_STATE_MIGRATING) {
    for (unsigned int attempt = 0; attempt < 2U && state == ST_STATE_MIGRATING; attempt++)
      if (migrate()) state = ST_STATE_READY;
    if (state == ST_STATE_MIGRATING) {
      (void)DebugLog_Printf("STORAGE: migration failed, layout 1 kept; retried at the next boot\r\n");
      state = ST_STATE_FAULT;
    }
  }
  for (;;) {
    if (xQueueReceive(queue, &q, pdMS_TO_TICKS(500)) == pdTRUE) {
      bool surge = q.kind == Q_SURGE || q.kind == Q_SURGE_CK;
      if (surge ? sgState == ST_STATE_READY : (state == ST_STATE_READY || (q.kind == Q_FORMAT && state != ST_STATE_FAULT))) handle(&q);
    }
    Supervisor_TaskHeartbeat(SUP_TASK_STORAGE);
  }
}

bool Storage_Start(void)
{
  if (task != NULL || queue == NULL) return task != NULL;
  /* Below Supervisor: a slow erase must never starve the watchdog kick. */
  task = xTaskCreateStatic(storageTask, "storage", sizeof(stack) / sizeof(stack[0]), NULL,
      osPriorityLow, stack, &tcb);
  return task != NULL;
}

static void post(QItem *q)
{
  bool surge = q->kind == Q_SURGE || q->kind == Q_SURGE_CK;
  if (queue == NULL || (surge ? sgState != ST_STATE_READY : (!readable() && q->kind != Q_FORMAT))) return;
  if (xQueueSend(queue, q, 0) != pdTRUE) dropped++;
}

void Storage_LogEvent(StEventType type, int32_t a, int32_t b, int32_t c, int32_t d)
{
  (void)d;
  QItem q; memset(&q, 0xFF, sizeof(q));
  q.kind = Q_EVENT;
  q.u.ev.rtc_s = Boot_RtcKept() ? Boot_RtcSeconds() : 0U;
  q.u.ev.uptime_s = (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ);
  q.u.ev.type = (uint16_t)type; q.u.ev.rsv = 0; q.u.ev.a = a; q.u.ev.b = b; q.u.ev.c = c;
  post(&q);
}

void Storage_SaveMinute(const HistEntry *e)
{
  QItem q; memset(&q, 0xFF, sizeof(q));
  q.kind = Q_MINUTE; q.u.hi.rtc_s = Boot_RtcSeconds(); q.u.hi.e = *e; q.u.hi.rsv = 0;
  post(&q);
}

void Storage_SaveHour(uint32_t rtc_s, const HistEntry *e)
{
  QItem q; memset(&q, 0xFF, sizeof(q));
  q.kind = Q_HOUR; q.u.hi.rtc_s = rtc_s; q.u.hi.e = *e; q.u.hi.rsv = 0;
  post(&q);
}

void Storage_CheckpointEnergy(uint64_t energy_uwh)
{
  if (energy_uwh == savedUwh) return;
  QItem q; q.kind = Q_ENERGY; q.u.uwh = energy_uwh;
  post(&q);
}

bool Storage_SetConfig(const StConfig *cfg)
{
  if (!readable()) return false;
  QItem q; q.kind = Q_CONFIG; q.u.cfg = *cfg;
  if (queue == NULL || xQueueSend(queue, &q, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  return true;
}

bool Storage_ConfigWritable(void) { return queue != NULL && readable(); }

bool Storage_SetChannelMask(uint8_t enabled)
{
  if (!Storage_ConfigWritable()) return false;
  QItem q; q.kind = Q_CHMASK; q.u.chmask = (uint8_t)(enabled & 0x0FU);
  return xQueueSend(queue, &q, 0) == pdTRUE;
}

void Storage_RequestFormat(void)
{
  if (queue == NULL || state == ST_STATE_FAULT) return;
  QItem q; q.kind = Q_FORMAT;
  (void)xQueueSend(queue, &q, pdMS_TO_TICKS(100));
}

void Storage_GetConfig(StConfig *out) { taskENTER_CRITICAL(); *out = config; taskEXIT_CRITICAL(); }
uint64_t Storage_RestoredEnergy(void) { return restoredUwh; }

void Storage_GetStatus(StStatus *out)
{
  taskENTER_CRITICAL();
  out->state = state; out->event_seq = evRing.seq; out->history_seq = hiRing.seq; out->energy_seq = enRing.seq;
  out->layout = layout;
  out->history_records = hiRing.count; out->dropped = dropped; out->write_errors = writeErrors;
  out->hourly_records = hoRing.count;
  out->energy_uwh_saved = savedUwh;
  out->surge_state = sgState; out->surge_seq = sgEvRing.seq; out->surge_ck_seq = sgCkRing.seq;
  out->surge_write_errors = sgWriteErrors;
  taskEXIT_CRITICAL();
}

uint32_t Storage_LastEventSeq(void) { return readable() ? evRing.seq : 0U; }

/* ---- readers -------------------------------------------------------------- */
static uint8_t readerBuf[SECTOR] __attribute__((section(".ccmbss")));   /* web readers, under lock */

uint32_t Storage_ReadEvents(StEvent *out, uint32_t max) { return Storage_ReadEventsBefore(UINT32_MAX, out, max); }

uint32_t Storage_ReadEventsBefore(uint32_t before_seq, StEvent *out, uint32_t max)
{
  if (!readable() || max == 0U || before_seq == 0U) return 0U;
  xSemaphoreTake(lock, portMAX_DELAY);
  uint32_t n = 0, addr = evRing.pos, expect = evRing.seq;
  if (before_seq <= expect) {
    /* skip the newer records: step back (expect - before_seq + 1) slots in the ring */
    uint32_t skip = expect - before_seq + 1U, slots = evRing.size / evRing.rec;
    if (skip >= slots) skip = slots;               /* older than the ring: nothing valid there */
    uint32_t off = (addr - evRing.base) / evRing.rec;
    off = (off + slots - (skip % slots)) % slots;
    addr = evRing.base + off * evRing.rec;
    expect = skip >= slots ? 0U : before_seq - 1U;
  }
  while (n < max && expect > 0U) {
    addr = addr == evRing.base ? evRing.base + evRing.size - evRing.rec : addr - evRing.rec;
    EventRec r;
    if (W25Q128_Read(CHIP, addr, &r, sizeof(r)) != W25Q128_OK || !recValid((uint8_t *)&r, sizeof(r)) || r.seq != expect) break;
    out[n].seq = r.seq; out[n].rtc_s = r.rtc_s; out[n].uptime_s = r.uptime_s; out[n].type = r.type;
    out[n].a = r.a; out[n].b = r.b; out[n].c = r.c; out[n].d = 0;
    n++; expect--;
  }
  xSemaphoreGive(lock);
  return n;
}

static uint32_t readHistRing(const Ring *g, uint32_t from_rtc_s, StHistoryFn fn, void *ctx);

uint32_t Storage_ReadHistory(uint32_t from_rtc_s, StHistoryFn fn, void *ctx)
{
  return readHistRing(&hiRing, from_rtc_s, fn, ctx);
}

uint32_t Storage_ReadHourly(uint32_t from_rtc_s, StHistoryFn fn, void *ctx)
{
  return readHistRing(&hoRing, from_rtc_s, fn, ctx);
}

static uint32_t readHistRing(const Ring *g, uint32_t from_rtc_s, StHistoryFn fn, void *ctx)
{
  if (!readable() || g->seq == 0U) return 0U;
  xSemaphoreTake(lock, portMAX_DELAY);
  uint32_t sectors = g->size / SECTOR, perSec = SECTOR / g->rec;
  uint32_t head = (g->pos - g->base) / SECTOR;                  /* sector being written */
  if ((g->pos - g->base) % SECTOR == 0U) head = (head + sectors - 1U) % sectors;
  /* walk back to the first sector that starts before from_rtc_s (or the oldest) */
  uint32_t start = head, steps = 0;
  HistRec r;
  while (steps < sectors - 1U) {
    uint32_t prev = (start + sectors - 1U) % sectors;
    if (W25Q128_Read(CHIP, g->base + start * SECTOR, &r, sizeof(r)) != W25Q128_OK) break;
    if (!recValid((uint8_t *)&r, sizeof(r)) || r.rtc_s < from_rtc_s) break;
    HistRec pr;
    if (W25Q128_Read(CHIP, g->base + prev * SECTOR, &pr, sizeof(pr)) != W25Q128_OK ||
        !recValid((uint8_t *)&pr, sizeof(pr)) || pr.seq >= r.seq) break;
    start = prev; steps++;
  }
  uint32_t n = 0, lastSeq = 0;
  for (uint32_t s = start, k = 0; k <= steps; k++, s = (s + 1U) % sectors) {
    if (W25Q128_Read(CHIP, g->base + s * SECTOR, readerBuf, SECTOR) != W25Q128_OK) break;
    for (uint32_t i = 0; i < perSec; i++) {
      HistRec *h = (HistRec *)&readerBuf[i * g->rec];
      if (!recValid((uint8_t *)h, g->rec) || h->seq <= lastSeq) break;

      lastSeq = h->seq;
      if (h->rtc_s >= from_rtc_s) { fn(h->rtc_s, &h->e, ctx); n++; }
    }
  }
  xSemaphoreGive(lock);
  return n;
}

/* ---- surge partition (chip 2) --------------------------------------------- */
StState Storage_SurgeState(void) { return sgState; }
uint32_t Storage_SurgeLastSeq(void) { return sgState == ST_STATE_READY ? sgEvRing.seq : 0U; }

bool Storage_SurgeLoadCounters(void *counters, uint32_t size)
{
  if (sgState != ST_STATE_READY || sgCkRing.seq == 0U || size != sizeof(SurgeCounters)) return false;
  /* newest valid checkpoint; a damaged newest record falls back to the one before (ringMount
   * stops at the last valid record of the newest sector) */
  uint32_t last = sgCkRing.pos == sgCkRing.base ? sgCkRing.base + sgCkRing.size - sgCkRing.rec : sgCkRing.pos - sgCkRing.rec;
  SgCkRec *k = (SgCkRec *)(void *)rbuf;           /* boot only, before the storage task writes */
  if (W25Q128_Read(SG_CHIP, last, k, sizeof(*k)) != W25Q128_OK || !recValid((uint8_t *)k, sizeof(*k))) return false;
  memcpy(counters, &k->c, sizeof(SurgeCounters));
  return true;
}

void Storage_SurgeAppend(const void *surgeEvent)
{
  QItem q; q.kind = Q_SURGE; memcpy(&q.u.sg, surgeEvent, sizeof(SurgeEvent));
  post(&q);
}

void Storage_SurgeCheckpoint(void)
{
  if (sgCkQueued || sgState != ST_STATE_READY) return;
  sgCkQueued = true;
  QItem q; q.kind = Q_SURGE_CK;
  if (queue == NULL || xQueueSend(queue, &q, 0) != pdTRUE) { sgCkQueued = false; dropped++; }
}

uint32_t Storage_ReadSurgeBefore(uint32_t before_seq, void *surgeEvents, uint32_t max)
{
  SurgeEvent *out = surgeEvents;
  if (sgState != ST_STATE_READY || max == 0U || before_seq == 0U) return 0U;
  xSemaphoreTake(lock, portMAX_DELAY);
  uint32_t n = 0, addr = sgEvRing.pos, expect = sgEvRing.seq;
  if (before_seq <= expect) {
    uint32_t skip = expect - before_seq + 1U, slots = sgEvRing.size / sgEvRing.rec;
    if (skip >= slots) skip = slots;
    uint32_t off = (addr - sgEvRing.base) / sgEvRing.rec;
    off = (off + slots - (skip % slots)) % slots;
    addr = sgEvRing.base + off * sgEvRing.rec;
    expect = skip >= slots ? 0U : before_seq - 1U;
  }
  while (n < max && expect > 0U) {
    addr = addr == sgEvRing.base ? sgEvRing.base + sgEvRing.size - sgEvRing.rec : addr - sgEvRing.rec;
    SgEvRec r;
    if (W25Q128_Read(SG_CHIP, addr, &r, sizeof(r)) != W25Q128_OK || !recValid((uint8_t *)&r, sizeof(r)) || r.seq != expect) break;
    SurgeEvent *e = &out[n];
    e->seq = r.seq; e->rtc_s = r.rtc_s; e->up_ms = r.up_ms;
    e->type = r.type; e->origin = r.origin; e->level = r.level; e->mask = r.mask; e->negative = r.negative;
    e->on_mask = r.on; e->mov_mask = r.movs; e->cm_reason = r.cm;
    e->peak_dv = r.peak_dv; e->t_over_us = r.t_over_us; e->t_clip_us = r.t_clip_us; e->collapsed = r.collapsed;
    e->wear_ppm = Surge_EventWear(r.type, r.t_clip_us);
    n++; expect--;
  }
  xSemaphoreGive(lock);
  return n;
}

void Storage_PackSurge(const void *surgeEvent, int32_t *a, int32_t *b, int32_t *c)
{
  const SurgeEvent *e = surgeEvent;
  uint32_t top = e->type == SURGE_T_COLLAPSED ? e->collapsed : e->peak_dv;
  *a = (int32_t)((top << 16) | (e->seq & 0xFFFFU));
  *b = (int32_t)((uint32_t)(e->mask & 15U) | (uint32_t)(e->negative & 15U) << 4 | (uint32_t)(e->level & 7U) << 8 |
       (uint32_t)(e->type & 7U) << 11 | (uint32_t)(e->origin & 3U) << 14 | (uint32_t)(e->on_mask & 15U) << 16 |
       (uint32_t)(e->mov_mask & 31U) << 20 | (uint32_t)(e->cm_reason & 7U) << 25);
  *c = (int32_t)((uint32_t)e->t_over_us << 16 | e->t_clip_us);
}
