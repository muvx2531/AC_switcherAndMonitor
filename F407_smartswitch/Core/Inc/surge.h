#ifndef SURGE_H
#define SURGE_H
#include <stdbool.h>
#include <stdint.h>

/* Surge detection (docs/surge-detection-design.md, phase S2).
 *
 * The DMA interrupt of the Acquisition service checks every fast sample (~128 kHz) of the
 * four (P-N) lines against the threshold and hands one SurgeRaw record per event to the
 * Acquisition task, which calls Surge_Process(). This module classifies the event
 * (surge / switching / cm_suspect, origin, level), keeps the counters and the MOV wear
 * index (D8) and serves them to the web and the remote link. S3: every counted event is kept on
 * flash chip 2 (Storage, surge partition) with a counter checkpoint at most once a minute, and
 * copied to the chip 1 event log (ST_EV_SURGE) for the remote link. The counters are reset only by
 * the serial command CLRSURGE on USART6 (D5 revised 2026-12-12, 0.13.2), never from the web or the
 * remote link.
 * Nothing here touches the relays. */

#define SURGE_LINES      4U
#define SURGE_LEVELS     4U
#define SURGE_MOVS       5U      /* R120 (input), R102, R107, R113, R119 (CH1..CH4 outputs) */
#define SURGE_RECENT     16U     /* events kept in RAM for /api/surge */

/* (P-N) counts: line volts = counts x 3.0 / 4096 x 200.1 */
#define SURGE_TH_COUNTS    2729  /* 400 V */
#define SURGE_L2_COUNTS    3071  /* 450 V */
#define SURGE_CLIP_COUNTS  3377  /* 495 V, just below the AMC3330 clip (~501 V) */
#define SURGE_PRE_COUNTS   3200U /* single-ended P or N above this: check the sample exactly */
#define SURGE_HOLD_SEQ     1280U /* 10 ms of fast samples below threshold ends an event */
#define SURGE_STUCK_SEQ    256U  /* 2 ms continuously above: fail-safe / overvoltage, not a surge */
#define SURGE_MAX_SEQ      128000U /* 1 s: force the event to end */

/* One event as seen by the DMA interrupt (fast-sample units). */
typedef struct {
  uint32_t start_seq;            /* fast-sample index of the first sample above threshold */
  uint32_t end_seq;              /* last sample above threshold */
  uint8_t mask_first;            /* lines above threshold within +-1 sample of the first */
  uint8_t mask_all;              /* lines above threshold at any time in the event */
  uint8_t negative;              /* per line: first excursion was negative */
  uint8_t flags;                 /* SURGE_RAW_* */
  uint16_t peak[SURGE_LINES];    /* max |P-N|, counts */
  uint16_t over[SURGE_LINES];    /* samples >= threshold */
  uint16_t clip[SURGE_LINES];    /* samples >= clip level */
} SurgeRaw;
#define SURGE_RAW_STUCK   0x01U  /* a line stayed above threshold > 2 ms */
#define SURGE_RAW_FORCED  0x02U  /* ended by the 1 s limit */
#define SURGE_RAW_CT      0x04U  /* CT input hit an ADC rail during the event */
#define SURGE_RAW_CT_ONLY 0x08U  /* short CT rail spike with no voltage event */
#define SURGE_RAW_TEST    0x10U  /* bench self-test (serial SURGETEST): not counted */
#define SURGE_RAW_DIAG    0x20U  /* task: a DIAG pin of the event lines was low when the record was read */
#define SURGE_TEST_COUNTS 2150   /* self-test threshold, 315 V: the 230 V sine peak (325 V) crosses it */

typedef enum { SURGE_T_SURGE = 0, SURGE_T_SWITCHING, SURGE_T_CM_SUSPECT, SURGE_T_TEST,
               SURGE_T_COLLAPSED,        /* summary of rate-limited events */
               SURGE_T_MAINS_EDGE,       /* 0.13.2: within 1 s of the supply going away or coming back
                                            (breaker, fan back-EMF): kept, no wear */
               SURGE_T_MEAS_FAULT        /* 0.13.2: repeats every mains half-cycle on one line: a
                                            measurement fault, not a surge: kept, no wear */
             } SurgeType;
/* Surge_Process hints from the task-side filter (acquisition.c, 1 s hold) */
#define SURGE_HINT_EDGE    0x01U
#define SURGE_HINT_REPEAT  0x02U
#define SURGE_RATE_PER_MIN 20U   /* events stored one by one per line and minute (design 7) */
typedef enum { SURGE_O_INCOMING = 0, SURGE_O_LOAD_SIDE, SURGE_O_UNKNOWN } SurgeOrigin;
typedef enum { SURGE_WEAR_OK = 0, SURGE_WEAR_WARN, SURGE_WEAR_REPLACE } SurgeWear;
/* cm_suspect reasons (bits) */
#define SURGE_CM_ON_OFF   0x01U  /* seen on ON and OFF lines at the same time */
#define SURGE_CM_CT       0x02U  /* CT spike without a voltage event */
#define SURGE_CM_DIAG     0x04U  /* an AMC DIAG pin was low after the event */

typedef struct {
  uint32_t seq;                  /* 1, 2, ... since boot (S3: persistent) */
  uint32_t rtc_s;                /* board RTC, s since 2000 */
  uint32_t up_ms;                /* uptime at the start of the event */
  uint8_t type;                  /* SurgeType */
  uint8_t origin;                /* SurgeOrigin */
  uint8_t level;                 /* 1..4, 0 for a CT-only spike or a collapsed summary */
  uint8_t mask;                  /* lines (mask_first) */
  uint8_t negative;              /* polarity of those lines */
  uint8_t on_mask;               /* lines that were ON (NC closed) */
  uint8_t mov_mask;              /* MOVs charged with this event (bit 0 = R120) */
  uint8_t cm_reason;             /* SURGE_CM_* */
  uint16_t peak_dv;              /* V x10, max over the lines; clipped events read ~4950 */
  uint16_t t_over_us;            /* max over the lines */
  uint16_t t_clip_us;
  uint16_t collapsed;            /* SURGE_T_COLLAPSED: events counted but not stored one by one */
  uint32_t wear_ppm;             /* added to each MOV in mov_mask */
} SurgeEvent;
_Static_assert(sizeof(SurgeEvent) == 32, "SurgeEvent size");

/* Persistent counters (flash chip 2 checkpoint; reset only by serial CLRSURGE). */
typedef struct {
  uint32_t last_seq;             /* newest event seq included in these counters */
  uint32_t surge[SURGE_LINES][SURGE_LEVELS];
  uint32_t switching[SURGE_LINES][SURGE_LEVELS];
  uint32_t total_surge, total_switching, cm_suspect, ignored, lost, collapsed, blind_s;
  uint32_t mov_l3[SURGE_MOVS], mov_l4[SURGE_MOVS], mov_wear_ppm[SURGE_MOVS];
  uint32_t board_wear;
  uint32_t ext_magic;             /* SURGE_CK_EXT: the fields below are valid (0.13.2; older records: 0xFF) */
  uint32_t mains_edge, meas_fault, clears;
} SurgeCounters;
#define SURGE_CK_EXT 0x53434B32U   /* "SCK2" */
_Static_assert(sizeof(SurgeCounters) <= 248, "SurgeCounters must fit a 256-byte record");

typedef struct {
  bool enabled;                  /* AMC fitted, rail on and settled */
  uint8_t en_mask;               /* lines being watched (DIAG OK) */
  bool blind;                    /* every line OFF: surges from the mains are not visible */
  uint32_t blind_s;              /* total blind time since boot */
  uint32_t surge[SURGE_LINES][SURGE_LEVELS];
  uint32_t switching[SURGE_LINES][SURGE_LEVELS];
  uint32_t total_surge, total_switching, cm_suspect;
  uint32_t ignored;              /* stuck / forced events (fail-safe, overvoltage) */
  uint32_t lost;                 /* records dropped because the ISR queue was full */
  uint32_t collapsed;            /* counted but not stored one by one (rate limit) */
  uint32_t mains_edge, meas_fault; /* 0.13.2 filter: not surges, no wear */
  uint32_t clears;               /* CLRSURGE count (persistent) */
  uint32_t mov_l3[SURGE_MOVS], mov_l4[SURGE_MOVS];
  uint32_t mov_wear_ppm[SURGE_MOVS];   /* 1,000,000 = 100 % */
  uint8_t board_wear;            /* SurgeWear, latched */
  uint32_t seq;                  /* last event seq (persistent) */
  uint8_t store;                 /* StState of the chip 2 surge partition */
  bool restored;                 /* counters loaded from flash at boot */
  bool has_last;
  SurgeEvent last;
} SurgeStatus;

/* Default task, after Storage_Init and before the Acquisition starts: counters and recent
 * events from flash chip 2. */
void Surge_Restore(void);
/* Storage task: the counters to checkpoint. */
void Surge_GetCounters(SurgeCounters *out);
/* Wear added to each charged MOV by an event (0 except type surge). */
uint32_t Surge_EventWear(uint8_t type, uint16_t t_clip_us);
/* Acquisition task: one call per record from the interrupt.
 now_seq = current fast-sample
 * index, fast_hz = fast sample rate. */
void Surge_Process(const SurgeRaw *r, uint32_t now_seq, float fast_hz, uint8_t hint);
/* Serial task (USART6 CLRSURGE only, D5 revised): zero every counter and the MOV wear, keep the
 * event seq and history, log ST_EV_SURGE_CLEAR with the old values, checkpoint at once.
 * False if the surge storage is not READY (nothing changed). */
bool Surge_Clear(void);
/* Acquisition task, once per second: watch state and blind time. */
void Surge_Second(bool enabled, uint8_t en_mask);
void Surge_NoteLost(uint32_t n);
/* A CT-only spike dropped because the AC supply dipped around it (cut / restore). */
void Surge_NoteCtDip(void);
/* Control task: called just before each PCA9536 latch write (switching window, 50 ms). */
void Surge_NoteSwitch(uint8_t mask);
/* True if up_ms (uptime, ms) is within the switching window of the last latch write. */
bool Surge_InSwitchWindow(uint32_t up_ms);   /* checks the last 4 latch writes (events are held 1 s) */
/* Any task. */
void Surge_GetStatus(SurgeStatus *out);
/* Newest first; returns the number copied. */
uint32_t Surge_GetRecent(SurgeEvent *out, uint32_t max);
/* i-th newest event (0 = newest); false past the end. */
bool Surge_GetRecentAt(uint32_t i, SurgeEvent *out);
const char *Surge_TypeName(uint8_t t);
const char *Surge_OriginName(uint8_t o);
const char *Surge_WearName(uint8_t w);
extern const char *const Surge_MovNames[SURGE_MOVS];

#endif
