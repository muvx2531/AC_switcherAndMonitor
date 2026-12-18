#ifndef STORAGE_H
#define STORAGE_H
#include <stdbool.h>
#include <stdint.h>
#include "pq_history.h"

/* Storage service (docs/architecture/tasks/storage.md, Phase 5a): the only writer of the
 * W25Q128 flash. Chip 1 layout 2 (surge design 7.2; layout 1 = fw <= 0.12.1, migrated at boot):
 *
 *   0x000000  4 KiB   config A        A/B copies, highest valid sequence wins
 *   0x001000  4 KiB   config B
 *   0x002000  4 KiB   superblock      layout magic/version
 *   0x010000  64 KiB  energy ring     16-byte checkpoints of the energy counter
 *   0x020000  1 MiB   (layout 1 event log, left as is after migration; reserved)
 *   0x120000  4 MiB   PQ history      32-byte minute records (~91 days)
 *   0x520000  4 MiB   event log       32-byte records, ring of 4 KiB sectors (131,072)
 *   0x920000  2 MiB   hourly PQ history 32-byte records (65,536 hours, ~7.5 years, 0.12.3)
 *   0xFFF000  4 KiB   reserved for the bring-up flash test

 * Chip 2 (firmware slots below 0x202000 belong to FOTA and the bootloader), surge partition
 * (docs/surge-detection-design.md 7.1; never erased by STFORMAT or FOTA, never reset):
 *   0x300000  4 KiB   surge superblock
 *   0x301000  64 KiB  surge counters  256-byte checkpoints (ring: older copies stay as fallback)
 *   0x320000  1 MiB   surge events    32-byte records (~32,000)
 *
 * Every record carries a sequence number and a CRC-32; a sector is erased just before
 * it is reused. Program operations are read back. Writes happen only in the storage
 * task; other tasks queue requests (non-blocking) and read through Storage_Read*.
 * Relay state is never restored from flash (I4). */

typedef enum {
  ST_EV_BOOT = 1,        /* a: reset cause index, b: reset count, c: safe mode */
  ST_EV_RELAY,           /* a: request id, b: type, c: channel mask, d: outcome<<8 | source */
  ST_EV_RULE_C,          /* a: released mask */
  ST_EV_SUPPLY,          /* a: 1 = 24 V present, 0 = lost */
  ST_EV_POWER_MODE,      /* a: from, b: to */
  ST_EV_PQ,              /* a: type (AcqPqEvent), b: duration ms, c: extreme V x10 */
  ST_EV_CONTACT,         /* a: channel, b: AcqPqContact */
  ST_EV_CT_REVERSED,     /* a: 1 set, 0 cleared */
  ST_EV_CONFIG,          /* a: config sequence */
  ST_EV_FORMAT,          /* storage formatted */
  ST_EV_FIRMWARE,        /* a: boot state (SswBootState), b: result (SswResult), c: version */
  ST_EV_REMOTE_CMD,      /* a: request id, b/c: first 8 bytes of the actor (remote link) */
  ST_EV_REMOTE_LINK,     /* a: 1 connected, 0 disconnected, b: peer IPv4 (network order) */
  ST_EV_SURGE,           /* copy of a stored surge event: see Storage_PackSurge */
  ST_EV_SURGE_WEAR,      /* a: board wear (SurgeWear), b: worst MOV wear ppm, c: MOV index */
  ST_EV_WATCHDOG,        /* previous run let the watchdog go: a: task (-1 none), b: heartbeat age ms,
                            c: uptime s at that moment, d: supervisor phase (0.12.4) */
  ST_EV_RETAIN,          /* expander lost power, relay state from BKP9R (0.13.0): a: OFF mask restored,
                            b: pins found as inputs, c: 1 = BKP9R valid */
  ST_EV_SURGE_CLEAR,     /* serial CLRSURGE (0.13.2): a: board wear before, b: worst MOV wear ppm before,
                            c: surges counted before, d: surge seq at the clear */
  ST_EV_CHANNELS,        /* channel enable mask changed (0.14.0): a: old mask, b: new mask,
                            c: source (CtrlSource) | released mask << 8 (coils released by the change) */
} StEventType;

typedef struct {
  uint32_t seq;
  uint32_t rtc_s;        /* RTC seconds since 2000-01-01 (0: RTC not trusted) */
  uint32_t uptime_s;
  uint16_t type;
  int32_t a, b, c, d;
} StEvent;

#define ST_REMOTE_KEY_MAX 64U

/* Remote link to the cabinet RPi (docs/remote-link-protocol.md). */
typedef struct {
  uint8_t enabled;       /* 0/1 */
  uint8_t ip_first;      /* last octet of the scan range, same subnet as the board */
  uint8_t ip_last;
  uint8_t min_gap_s;     /* per channel, between REMOTE state changes */
  uint8_t max_per_min;   /* REMOTE relay commands per minute */
  uint8_t interval_s;    /* status period */
  uint16_t port;
  uint32_t fixed_ip;     /* network order; 0 = scan the range */
  char key[ST_REMOTE_KEY_MAX + 1];   /* shared key, "" = not set (link stays off) */
} StRemoteConfig;

typedef struct {
  uint32_t seq;          /* config generation, set by Storage */
  uint8_t amc_fitted;    /* 0xFF = follow build default (ACQ_AMC_FITTED) */
  uint8_t ch_enabled;    /* 0.14.0: bit0..3 = CH1..4 enabled (default 0x0F). Changed only through
                            Storage_SetChannelMask; Storage_SetConfig keeps the stored value. */
  int16_t ct_phase_cdeg; /* CT phase lead, 0.01 degree */
  StRemoteConfig remote;
} StConfig;

/* Defaults for a board whose config predates the remote link. */
void Storage_RemoteDefaults(StRemoteConfig *r);

typedef enum {
  ST_STATE_INIT = 0,
  ST_STATE_READY,
  ST_STATE_UNFORMATTED,  /* foreign data found: writes disabled until serial STFORMAT */
  ST_STATE_FAULT,        /* flash not answering or repeated write failures */
  ST_STATE_MIGRATING,    /* layout 1 -> 2 copy running after boot: reads OK, writes wait in the queue */
} StState;

typedef struct {
  StState state;
  uint32_t event_seq, history_seq, energy_seq;
  uint32_t layout;               /* chip 1 superblock layout (2 since 0.12.2) */
  uint32_t history_records;      /* valid minute records on flash */
  uint32_t hourly_records;       /* valid hourly records on flash (layout 2) */
  uint32_t dropped;              /* requests dropped because the queue was full */
  uint32_t write_errors;
  uint64_t energy_uwh_saved;
  StState surge_state;           /* chip 2 surge partition */
  uint32_t surge_seq, surge_ck_seq;
  uint32_t surge_write_errors;
} StStatus;

/* Default task, after W25Q128_Init and before Acquisition_Start: mounts chip 1, loads the
 * config and the last energy checkpoint, finds the log heads. May take ~1 s. */
bool Storage_Init(void);
bool Storage_Start(void);

/* Any task (not ISR). Non-blocking; dropped and counted when the queue is full. */
void Storage_LogEvent(StEventType type, int32_t a, int32_t b, int32_t c, int32_t d);
void Storage_SaveMinute(const HistEntry *e);
/* One hourly entry; rtc_s = last second of that RTC hour. */
void Storage_SaveHour(uint32_t rtc_s, const HistEntry *e);
void Storage_CheckpointEnergy(uint64_t energy_uwh);
bool Storage_SetConfig(const StConfig *cfg);
/* Control task only (Control_SetEnabled): store a new channel enable mask, keeping the rest of
 * the config. Non-blocking; false if storage is not writable or the queue is full. */
bool Storage_SetChannelMask(uint8_t enabled);
/* True when a config write would be accepted (READY or MIGRATING). */
bool Storage_ConfigWritable(void);
/* Erase the Storage partitions of chip 1 and format (serial STFORMAT only). */
void Storage_RequestFormat(void);

void Storage_GetConfig(StConfig *out);
uint64_t Storage_RestoredEnergy(void);
void Storage_GetStatus(StStatus *out);
const char *Storage_StateName(StState s);

/* Readers (web, task context). Newest first, up to max; returns the count. */
uint32_t Storage_ReadEvents(StEvent *out, uint32_t max);
/* Same, starting below before_seq (UINT32_MAX = newest). */
uint32_t Storage_ReadEventsBefore(uint32_t before_seq, StEvent *out, uint32_t max);
/* Sequence number of the newest event written to flash (0 = none). */
uint32_t Storage_LastEventSeq(void);
/* Iterate history records with rtc_s >= from_rtc_s, oldest first. */
typedef void (*StHistoryFn)(uint32_t rtc_s, const HistEntry *e, void *ctx);
uint32_t Storage_ReadHistory(uint32_t from_rtc_s, StHistoryFn fn, void *ctx);
/* Same for the hourly records. */
uint32_t Storage_ReadHourly(uint32_t from_rtc_s, StHistoryFn fn, void *ctx);


/* ---- surge partition (chip 2) ---- */

StState Storage_SurgeState(void);
/* Default task, at boot (after Storage_Init): newest checkpoint. False if none. */
bool Storage_SurgeLoadCounters(void *counters, uint32_t size);
uint32_t Storage_SurgeLastSeq(void);
/* Any task: queue one event (seq already assigned) / ask for a counter checkpoint. */
void Storage_SurgeAppend(const void *surgeEvent);
void Storage_SurgeCheckpoint(void);
/* Newest first below before_seq (UINT32_MAX = newest); returns the count (SurgeEvent). */
uint32_t Storage_ReadSurgeBefore(uint32_t before_seq, void *surgeEvents, uint32_t max);
/* ST_EV_SURGE fields: a = peak_dv << 16 | (seq & 0xFFFF) (collapsed: count instead of peak),
 * b = mask | negative << 4 | level << 8 | type << 11 | origin << 14 | on << 16 | movs << 20 | cm << 25,
 * c = t_over_us << 16 | t_clip_us. */
void Storage_PackSurge(const void *surgeEvent, int32_t *a, int32_t *b, int32_t *c);


#endif
