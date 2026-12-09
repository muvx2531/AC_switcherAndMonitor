#include "supervisor.h"
#include "boot.h"
#include "debug_log.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"
#include "main.h"
#include "storage.h"

extern RTC_HandleTypeDef hrtc;

#define KICK_PERIOD_MS 200U        /* STWD100 timeout 1.12 s */
#define BOOT_DEADLINE_MS 15000U    /* whole boot incl. network init */
#define HEARTBEAT_TIMEOUT_MS 2000U
#define STABLE_UPTIME_MS (BOOT_SAFE_MODE_WINDOW_S * 1000U)
/* Why the watchdog was let go, kept in RTC backup registers across the reset (0.12.4):
 * DR10 = 0xA5 << 24 | phase << 20 | task << 16 | heartbeat age ms (saturated at 65535),
 * DR11 = uptime s at that moment. Logged as ST_EV_WATCHDOG at the next boot. */
#define BKP_WDT_MAGIC 0xA5000000U

typedef enum { PHASE_BOOT, PHASE_RUN, PHASE_BOOT_TIMEOUT, PHASE_HEARTBEAT_LOST } Phase;

static volatile Phase phase = PHASE_BOOT;
static volatile TickType_t lastBeat[SUP_TASK_COUNT];
static volatile bool registered[SUP_TASK_COUNT];
static volatile int lostTask = -1;
static volatile bool wdtTest;          /* serial WDTTEST: default task stops its heartbeat */
static uint32_t bootGapMs;             /* longest kick gap during the boot phase */

static const char *const taskNames[SUP_TASK_COUNT] = { "defaultTask", "control", "acq", "power", "storage" };

/* Static allocation; the stack lives in CCM (never used for DMA). */
static StaticTask_t tcb;
static uint32_t stack[256] __attribute__((section(".ccmram")));

static void supervisorTask(void *argument)
{
  (void)argument;
  const TickType_t start = xTaskGetTickCount();
  bool reported = false, counterCleared = false;
  for (;;) {
    TickType_t now = xTaskGetTickCount();
    bool kick = false;
    if (phase == PHASE_BOOT) {
      if (now - start < pdMS_TO_TICKS(BOOT_DEADLINE_MS)) kick = true;
      else phase = PHASE_BOOT_TIMEOUT;
    } else if (phase == PHASE_RUN) {
      if (bootGapMs == 0U) {           /* first pass in run phase: report the boot phase */
        bootGapMs = Boot_WdtMaxGapMs() + 1U;
        (void)DebugLog_Printf("SUP: boot phase done in %lu ms, longest watchdog gap %lu ms (limit 1120)\r\n",
            (unsigned long)((now - start) * portTICK_PERIOD_MS), (unsigned long)Boot_WdtMaxGapMs());
        Boot_WdtResetMaxGap();
      }
      kick = true;
      for (int t = 0; t < (int)SUP_TASK_COUNT; t++) {
        if (!registered[t]) continue;
        /* Read the heartbeat before the tick count. A higher-priority task can beat between
         * the two reads; with the tick read first, (now - beat) wrapped to ~2^32 and a fresh
         * task looked lost (false watchdog resets every few hours, fixed in 0.12.4). */
        TickType_t beat = lastBeat[t];
        if ((TickType_t)(xTaskGetTickCount() - beat) >= pdMS_TO_TICKS(HEARTBEAT_TIMEOUT_MS)) {
          kick = false; lostTask = t; phase = PHASE_HEARTBEAT_LOST; break;
        }
      }
      if (kick && !counterCleared && now - start >= pdMS_TO_TICKS(STABLE_UPTIME_MS)) {
        Boot_ClearResetCount();
        counterCleared = true;
        (void)DebugLog_Printf("SUP: stable for %u min, reset counter cleared\r\n",
            (unsigned)(STABLE_UPTIME_MS / 60000U));
      }
    }
    if (kick) {
      Boot_WdtKick();
    } else if (!reported) {
      /* With jumper DIS_WDT fitted the board keeps running; otherwise it resets. */
      reported = true;
      int lt = lostTask;
      uint32_t age = lt >= 0 ? Supervisor_HeartbeatAgeMs((SupTask)lt) : 0U;
      if (age > 0xFFFFU) age = 0xFFFFU;
      HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR11, (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ));
      HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR10, BKP_WDT_MAGIC | ((uint32_t)phase << 20) |
          ((uint32_t)(lt >= 0 ? lt : 15) << 16) | age);
      (void)DebugLog_Printf("SUP: stopped kicking watchdog (%s%s%s, age %lu ms)\r\n", Supervisor_Phase(),
          lt >= 0 ? ": " : "", lt >= 0 ? taskNames[lt] : "", (unsigned long)age);
    }
    vTaskDelay(pdMS_TO_TICKS(KICK_PERIOD_MS));
  }
}

bool Supervisor_Start(void)
{
  const osThreadAttr_t attr = {
    .name = "supervisor",
    .cb_mem = &tcb, .cb_size = sizeof(tcb),
    .stack_mem = stack, .stack_size = sizeof(stack),
    .priority = osPriorityBelowNormal,
  };
  return osThreadNew(supervisorTask, NULL, &attr) != NULL;
}

void Supervisor_WdtTest(void) { wdtTest = true; }
bool Supervisor_WdtTestActive(void) { return wdtTest; }
uint32_t Supervisor_BootGapMs(void) { return bootGapMs ? bootGapMs - 1U : 0U; }

void Supervisor_BootComplete(void)
{
  Supervisor_TaskHeartbeat(SUP_TASK_DEFAULT);
  if (phase == PHASE_BOOT) phase = PHASE_RUN;
}

void Supervisor_TaskHeartbeat(SupTask t)
{
  if ((unsigned)t >= SUP_TASK_COUNT) return;
  lastBeat[t] = xTaskGetTickCount();
  registered[t] = true;
}

const char *Supervisor_Phase(void)
{
  switch (phase) {
    case PHASE_BOOT: return "boot";
    case PHASE_RUN: return "run";
    case PHASE_BOOT_TIMEOUT: return "boot_timeout";
    default: return "heartbeat_lost";
  }
}

const char *Supervisor_LostTask(void)
{
  int t = lostTask;
  return t >= 0 ? taskNames[t] : NULL;
}

uint32_t Supervisor_HeartbeatAgeMs(SupTask t)
{
  if ((unsigned)t >= SUP_TASK_COUNT || !registered[t]) return UINT32_MAX;
  TickType_t beat = lastBeat[t];                 /* before the tick count: see supervisorTask */
  return (uint32_t)((TickType_t)(xTaskGetTickCount() - beat) * portTICK_PERIOD_MS);
}

static uint32_t prevWdt, prevWdtUp;

void Supervisor_ReportPreviousStop(void)
{
  HAL_PWR_EnableBkUpAccess();                   /* DBP: also set by Boot/Control, harmless twice */
  uint32_t v = HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_DR10);
  if ((v & 0xFF000000U) != BKP_WDT_MAGIC) return;
  prevWdt = v; prevWdtUp = HAL_RTCEx_BKUPRead(&hrtc, RTC_BKP_DR11);
  HAL_RTCEx_BKUPWrite(&hrtc, RTC_BKP_DR10, 0U);
  uint32_t task = (v >> 16) & 15U;
  (void)DebugLog_Printf("SUP: before this boot the watchdog was let go at uptime %lu s (phase %lu, task %s, age %lu ms)\r\n",
      (unsigned long)prevWdtUp, (unsigned long)((v >> 20) & 15U),
      task < SUP_TASK_COUNT ? taskNames[task] : "none", (unsigned long)(v & 0xFFFFU));
  Storage_LogEvent(ST_EV_WATCHDOG, task < SUP_TASK_COUNT ? (int32_t)task : -1,
                   (int32_t)(v & 0xFFFFU), (int32_t)prevWdtUp, (int32_t)((v >> 20) & 15U));
}

bool Supervisor_PreviousStop(int *task, uint32_t *age_ms, uint32_t *up_s)
{
  if (!prevWdt) return false;
  uint32_t t = (prevWdt >> 16) & 15U;
  *task = t < SUP_TASK_COUNT ? (int)t : -1; *age_ms = prevWdt & 0xFFFFU; *up_s = prevWdtUp;
  return true;
}

const char *Supervisor_TaskName(SupTask t)
{
  return (unsigned)t < SUP_TASK_COUNT ? taskNames[t] : "?";
}
