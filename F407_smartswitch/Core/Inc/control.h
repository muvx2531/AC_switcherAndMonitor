#ifndef CONTROL_H
#define CONTROL_H
#include <stdbool.h>
#include <stdint.h>

/* Control service: sole owner of the relay state and the only writer of the
 * PCA9536 after boot. See docs/architecture/tasks/control.md. Invariants (0.13.0):
 * I1 read the expander first, I2 never change coil state on its own except
 * (a) user command, (b) finishing a timed command (also after reset), (c) when the
 * 24 V coil supply is gone, end running power-cycles with latch LOW (steady OFF
 * commands keep their latch: the relay state is retained); I3 no write while the
 * state is unknown; I4 after expander power-on (pins back to input) restore the
 * steady OFF mask from RTC BKP9R, only if its magic and check are valid. */

#define CONTROL_CHANNELS 4U
#define CONTROL_ALL_CHANNELS 0x0FU
#define CONTROL_DEFAULT_CYCLE_S 10U
#define CONTROL_MAX_CYCLE_S 600U

typedef enum { CTRL_SET_ON, CTRL_SET_OFF, CTRL_POWER_CYCLE, CTRL_CANCEL_CYCLE } CtrlType;
/* Values are stored in the event log (ST_EV_RELAY): append only. */
typedef enum { SRC_WEB, SRC_SERIAL, SRC_LOCAL, SRC_SYSTEM, SRC_REMOTE } CtrlSource;

typedef struct {
  CtrlType type;
  uint8_t channel_mask;   /* bit0..3 = CH1..4 */
  uint16_t duration_s;    /* POWER_CYCLE: 1..600, 0 = default 10 s */
  CtrlSource source;
} ControlRequest;

typedef enum {
  CTRL_SUBMIT_ACCEPTED,
  CTRL_SUBMIT_BUSY,              /* queue full */
  CTRL_SUBMIT_REJECTED_INVALID,
  CTRL_SUBMIT_REJECTED_NO_COIL_SUPPLY,
  CTRL_SUBMIT_REJECTED_STATE_UNKNOWN,
  CTRL_SUBMIT_NOT_READY,
  CTRL_SUBMIT_REJECTED_LOCAL_CONTROL,   /* button control mode active: web/serial refused (D1) */
} CtrlSubmitResult;

typedef enum { OUT_PENDING, OUT_APPLIED, OUT_FAILED, OUT_SUPERSEDED, OUT_UNKNOWN, OUT_REJECTED } CtrlOutcomeState;

typedef struct {
  uint32_t request_id;
  CtrlOutcomeState state;
  const char *reason;     /* static string or NULL */
} CtrlOutcome;

typedef enum { EFF_ON, EFF_OFF, EFF_UNKNOWN } CtrlEffective;

typedef struct {
  bool available;          /* Control task running */
  bool state_known;        /* last PCA read-back succeeded */
  bool coil_supply;        /* confirmed 24 V coil supply (PB3) */
  uint8_t latch;           /* PCA output latch, low nibble */
  uint8_t config;          /* PCA configuration, low nibble (1 = input) */
  CtrlEffective effective[CONTROL_CHANNELS];
  uint16_t cycle_remaining_s[CONTROL_CHANNELS];
  CtrlSource last_source[CONTROL_CHANNELS];
  uint32_t glitch_count;   /* PB3 edges rejected by the confirmation filter */
  uint32_t supply_releases;/* times rule (c) released latches */
  const char *boot_note;   /* result of the pending_restore check at boot */
  bool local_lock;         /* button control mode active: web/serial commands refused */
  uint8_t commanded_off;   /* latch HIGH on an output pin: OFF commanded (acts only with 24 V) */
  uint8_t retained_off;    /* steady OFF mask saved in BKP9R (restored after expander power loss) */
  const char *retain_note; /* how the relay state was found at boot */
} ControlSnapshot;

/* Boot, before the PCA9536 init: steady OFF mask saved in BKP9R (0 if not valid). The init
 * preloads it into pins that are still inputs (expander lost power), I4. */
uint8_t Control_BootRetainedOffMask(bool *valid);
/* Boot, after the PCA9536 init: config register before the init and the preload used. */
void Control_NoteBootExpander(bool read_ok, uint8_t config_before, uint8_t preload);
/* Start once from task context after I2C init and the PCA9536 boot read. */
bool Control_Start(void);
/* Task context. On ACCEPTED, *out_request_id identifies the outcome. */
CtrlSubmitResult Control_Submit(const ControlRequest *req, uint32_t *out_request_id);
/* false if the id is unknown or has dropped out of the outcome history. */
bool Control_GetOutcome(uint32_t request_id, CtrlOutcome *out);
void Control_GetSnapshot(ControlSnapshot *out);
/* Local UI button control mode (decision D1, 2026-11-25: buttons have authority). While
 * the lock is held, Control_Submit refuses SRC_WEB, SRC_SERIAL and SRC_REMOTE requests. The holder
 * refreshes it at least every few seconds; it expires by itself 15 s after the last
 * refresh, so a stuck UI never locks out the web for good. */
void Control_LocalLock(bool on);
const char *Control_OutcomeName(CtrlOutcomeState state);
const char *Control_SubmitResultName(CtrlSubmitResult result);

#endif
