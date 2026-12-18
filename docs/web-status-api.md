# Web UI and HTTP API (draft)

Design draft 2026-11-23; firmware side not implemented. The page has four tabs:

| Tab | Available when | Notes |
|---|---|---|
| Status | Phase 0.5 (read-only status web) | raw readings only, no login |
| Relays | after the Control service (Phase 2) | commands through `Control_Submit`; disabled while `control.available` is false or absent |
| Network | Phase 6 | DHCP / static with safe apply and automatic revert |
| Firmware | Phase 5 (bootloader + storage partitions) | FOTA draft only |

## Files

- `F407_smartswitch/web/index.html`: single self-contained page (HTML + CSS + JS, no
  external resources), ~28 KB raw / ~10 KB gzip. Embedded in flash and served at `/`.
- Opened outside HTTP (file preview) or with `?mock`, it uses a built-in mock API
  (mock password `demo`) and shows a "Mock data" badge. Served by the board it polls
  `GET /api/status` every 1 s, times out after 2.5 s and shows "Disconnected" after two failures.
- UI language: English. Primary device: laptop (responsive down to phone width).

## Authentication (implemented in Phase 2, bench version)

- **One shared password for all boards** (owner decision 2026-11-23, for field staff
  convenience). It is set at build time in `Core/Inc/web_secrets.h`, which is **not in git**
  (`.gitignore`); copy `web_secrets.example.h`, set 8–15 characters, rebuild. After creating
  or changing the file do a clean build (or touch `web_auth.c`): make does not track it.
  The value is never logged. Without the file the firmware falls back to a per-board password
  derived from the STM32 UID and prints it on the serial console. **Later (Storage):** the
  shared password can be provisioned and changed without rebuilding (stored as a salted hash).
- `POST /api/login {password}` → `{csrf: <32 hex>}` (random, STM32 RNG). Every POST after
  sign-in carries it as `token` in the JSON body (the page adds it automatically); missing or
  expired → 401. Sessions: 4 max, 30 min idle. No cookie.
- 5 wrong passwords (sign-in or re-authentication) → 30 s lockout, HTTP 429.
- Re-authentication: requests that remove power from equipment (`SET_OFF`, `POWER_CYCLE`),
  network changes and firmware apply also carry `password` in the body. `SET_ON`
  (the safe direction) needs only the session.
- Plain HTTP sends the password unencrypted: acceptable only on the cabinet LAN or through
  the router VPN (decision S7-4). Never port-forward the board.

## Control and configuration endpoints

Implemented in Phase 2: `POST /api/login`, `POST /api/logout {token}`, `POST /api/session {token}` (200 if the session is still valid, 401 if not; sessions are lost on every restart),
`POST /api/relay`, `GET /api/relay/outcome?id=` and `control` in `/api/status`
(`available`, `state_known`, `coil_supply`, `cycle_remaining_s[4]`, `effective[4]`,
`glitches`, `supply_releases`, `boot_note`). Network and firmware endpoints still return 501.

Since 0.13.0 the relay state is retained through power loss (decision S8-1):
- `control.commanded[4]` (`ON`/`OFF`/`UNKNOWN`): the command each channel holds. Differs from
  `effective` while there is no 24 V (`commanded` OFF, `effective` ON: the load goes off when
  24 V returns).
- `control.retained_off`: OFF mask saved in RTC BKP9R (bit 0 = CH1).
- `control.retain_note`: how the state was found at boot (kept by the expander / restored from
  the backup register / nothing saved: all ON).
- `SET_OFF` is accepted without 24 V and acts when 24 V returns; only `POWER_CYCLE` gets
  `NO_COIL_SUPPLY`. `supply_releases` now counts power-cycles ended by a 24 V loss (they end ON).
- Event type 17 "Relay state restored" (a = OFF mask restored, b = expander pins found as inputs,
  c = 1 if BKP9R was valid); type 3 now means "power-cycle ended by 24 V loss".

| Method / path | Body | Response | Errors |
|---|---|---|---|
| `POST /api/relay` | `{type: SET_ON\|SET_OFF\|POWER_CYCLE\|CANCEL_CYCLE, channel_mask, duration_s, password?}` | `{request_id}` | 403 bad password, 409 `{reason: NO_COIL_SUPPLY|STATE_UNKNOWN|LOCAL_CONTROL}` (LOCAL_CONTROL: button control mode active on the board)\|STATE_UNKNOWN}`, 400 `INVALID`, 503 queue busy |
| `POST /api/channels` | `{enabled_mask: 0..15, password}` (0.14.0) | `{enabled_mask, released_mask}` after Control applied it: disabled channels get their coil released first (load ON), then the mask is stored and logged (event 19) | 403 password, 429, 400 `INVALID`, 409 `{reason: LOCAL_CONTROL\|STATE_UNKNOWN\|I2C}`, 503 `{reason: STORAGE\|BUSY\|NOT_READY\|TIMEOUT}` |
| `GET /api/relay/outcome?id=` | — | `{state: PENDING\|APPLIED\|FAILED\|SUPERSEDED\|UNKNOWN}` | 404 expired |
| `POST /api/remote` | `{enabled, ip_first, ip_last, port, fixed_ip, interval_s, min_gap_s, max_per_min, key?, clear_key?, password}` | `{}`; remote link settings (0.9.0, `docs/remote-link-protocol.md`). `key` empty or absent keeps the current key; the key is never returned | 403, 400 out of range, 503 storage not ready |
| `POST /api/network` | `{mode: dhcp\|static, ip, mask, gw, dns, password}` | `{}` then the board switches | 403, 400 invalid |
| `POST /api/network/confirm` | — (sent from the new address) | `{}` | 409 nothing pending |
| `GET /api/fw/status` | — | `{running:{version,build,confirmed}, bootloader, slot:{state,version,size,check}, step, failed, history[]}` | — |
| `POST /api/fw/upload` | raw image stream | progress via `fw/status` | 403, 413 too large, 422 verify failed |
| `POST /api/fw/apply` | `{password}` | `{}` then reboot | 403, 409 slot not valid |

Network safe apply: the board applies the new settings, keeps the previous ones for 120 s
and reverts unless `POST /api/network/confirm` arrives on the new address. Serial remains
the fallback for recovery.

Firmware update steps shown on the page: Upload → Verify (size, CRC, signature) → Ready →
Reboot → Boot check → Committed (or rolled back by the bootloader). Relay states are kept
across the reboot (invariants I1–I4).

Since 0.14.0 (channel enable, boards built with only some relays/AMC3330 fitted):
- `channels: {enabled_mask, enabled: [bool x4]}` and `control.enabled_mask` (bit 0 = CH1, default 15).
  `storage.config.ch_enabled` is the stored value (same after the change is written).
- A disabled channel: `acq.ac[n].state` = `DISABLED` (`v_x10`/`rms_raw` null), `amc_diag[n]` = 1,
  `pq.contact[n]` = `UNKNOWN`; it is never the power reference line (`pq.ref_line`), never a surge
  line and its coil is kept released. `POST /api/relay` on it: 409 `{reason: CHANNEL_DISABLED}`.
- Event 19 `CHANNELS`: a = old mask, b = new mask, c = source | released mask << 8 (a = b: the board
  released the coil of a disabled channel by itself, e.g. at boot).

Since 0.9.0 `/api/status` also carries `remote` (link state, counters and settings, never the key) and
`time {valid, unix}` (wall clock once the RPi set it).

`/api/status` additionally carries, once Control exists:
`"control": {"available": true, "coil_supply": true, "cycle_remaining_s": [0,0,0,0]}`.

## `GET /api/status`

`Content-Type: application/json`, `Cache-Control: no-store`. Every field is a raw reading
or driver state; the page labels raw values and does not interpret polarity.

```json
{
  "fw":    { "build": "string", "uptime_ms": 8500 },
  "net":   { "link": true, "mode": "dhcp|static", "ip": "192.168.1.10",
             "mask": "255.255.255.0", "gw": "192.168.1.1",
             "mac": "06:3A:1F:52:9C:04", "phy_id": "0007:C131" },
  "relay": { "ok": true, "err": 0, "output": 2, "input": 242, "config": 240 },
  "power": { "vin_detect": 1, "efuse_ilim": 1, "chrg": 1, "fault": 1 },
  "vbat":  { "ok": true, "raw": 3207, "mv_est": 6553 },
  "amc_diag": [1, 1, 1, 0],
  "flash": [ { "ok": true, "jedec": "EF 40 18" }, { "ok": true, "jedec": "EF 40 18" } ],
  "sys":   { "heap_free": 24800, "heap_min": 15912, "heap_total": 32768,
             "log": { "queued": 0, "high": 412, "dropped": 0,
                      "dma_start_err": 0, "dma_xfer_err": 0 },
             "tasks": [ { "name": "defaultTask", "prio": 24, "stack_free": 180 } ] }
}
```

| Field | Source today | Notes |
|---|---|---|
| `relay.output/input/config` | `PCA9536_ReadRegisters` (read-only, through the I2C bus mutex) | numbers; bit n = CH(n+1). `config` bit 1 = pin is input. `ok=false` + `err` (I2cBusResult) when the read fails; page shows UNKNOWN |
| `power.*` | GPIO levels PB3, PB9, PE13, PE11 | 0/1 or `null` if unavailable |
| `vbat.raw`, `vbat.mv_est` | ADC2 rank 9 (IN13), estimate as in `backup-command.md` | needs one ADC owner shared by serial `BACKUP/BATV` and the web |
| `amc_diag` | GPIO PD8/PD10/PD12/PD14, **debounced since 0.13.2** (10 ms polls: 3 lows = 0, 10 highs = 1) | `null` entries allowed |
| `remote.net` | 0.13.2: last `net` from the RPi `{internet, server, age_s}` (`null` entries = not reported), `null` if none in this session | |
| `amc_diag_raw`, `amc_diag_glitch`, `amc_diag_edges` | 0.13.2: pin level now; short lows (1-2 polls) that did not confirm; EXTI falling edges since boot | per channel |
| `acq.ct.ma`, `pq.p_dw/s_dva/q_dvar` | 0.13.2: below 25 mA (CT noise floor, ~12 mA with no load) the current, P, S and Q read 0 and no energy is added | |
| `flash[]` | JEDEC ID read once at boot via `w25q128` driver | cached, not re-read per request |
| `net.*` | CycloneTCP interface + PHY probe | `mode` becomes `dhcp` when the DHCP lease is used |
| `sys.*` | `xPortGetFreeHeapSize`, `xPortGetMinimumEverFreeHeapSize`, `uxTaskGetSystemState`, `DebugLog_GetStats` | `stack_free` in words |

### Surge fields (fw ≥ 0.11.0; storage since 0.12.0)

`surge` block (docs/surge-detection-design.md, docs/surge-s2-detector.md, docs/surge-s3-storage.md):

| Field | Notes |
|---|---|
| `enabled`, `lines` | detector running; bit mask of watched lines (AMC fitted, rail settled, DIAG high) |
| `blind`, `blind_s` | every output OFF (mains surges not visible); total blind seconds |
| `total`, `switching`, `cm_suspect` | counts since the last serial `CLRSURGE` (D5 revised 0.13.2); self-test events are not counted |
| `mains_edge`, `meas_fault`, `clears` | 0.13.2: events near the supply going away / coming back, repeating measurement-fault events (both no wear); number of `CLRSURGE` |
| `ignored`, `lost`, `collapsed` | stuck/forced or CT spikes at an AC dip; ISR queue overflow; counted but not stored one by one (rate limit 20/min/line) |
| `by_line[4][4]`, `by_line_switching[4][4]` | count per line (CH1..CH4) and level (L1..L4) |
| `mov[5]` | `{name, l3, l4, wear_ppm}` for R120 (input), R102, R107, R113, R119; 1,000,000 ppm = 100 % |
| `board_wear` | `OK` / `WARN` (50 %) / `REPLACE_BOARD` (100 %), latched |
| `seq`, `store`, `restored` | newest surge event seq; chip 2 partition state; counters loaded from flash at boot |
| `last` | newest event (same object as in `/api/surge`) or `null` |

`sys.watchdog.prev_stop` `{task, age_ms, at_up_s}` (0.12.4, only after a watchdog reset: the task whose heartbeat was lost before this boot). `storage.layout` (2 since 0.12.2), `storage.hourly_records` (0.12.3) and `storage.surge` `{state, event_seq, checkpoint_seq, write_errors}`.

`GET /api/surge[?n=N][&before=SEQ]` (login not needed, like `/api/status`):
`{"rtc_s", "uptime_ms", "last_seq", "events":[{seq, rtc_s, up_ms, type, origin, level, lines, negative,
on, movs, cm, peak_dv, t_over_us, t_clip_us, wear_ppm, collapsed}]}`, newest first. Without `before`:
the RAM list (16, filled from flash at boot). With `before`: flash chip 2, up to 50 events with
seq < `before`. `type` = `surge` / `switching` / `cm_suspect` / `test` / `collapsed` / `mains_edge` / `meas_fault` (0.13.2).


## Firmware implementation (Phase 0.5, branch `feature/status-web`)

Built in Debug and Release with 0 errors / 0 warnings on 2026-11-23.

**Hardware test 2026-11-23 (Debug build, direct cable to PC 192.168.0.222, relays not fitted,
no AC):** boot log showed PCA9536 kept `config=0 latch=0`, both flash IDs `EF 40 18`, MAC
`02:A2:C0:99:BD:88`, DHCP start, then the static fallback `192.168.0.223/24` at ~12.6 s.
Ping 0% loss. `GET /` returned the page gzip-encoded; the page rendered live in a browser.
Soak: two clients polled `/api/status` every 1 s for 180 s (plus one browser tab):
354 requests, 0 failures, log drops 0. Heap minimum ever 17,592 B of 49,152 B (heap free
~25.5 KB at the end). Minimum stack free (words): IDLE 105, Tmr Svc 214, debugTx 217,
defaultTask 282, TCP/IP 403, debugRx 460, HTTP Connection 478, HTTP Listener 511.
The first test run showed `defaultTask` at only 26 words free; its stack was raised from
256 to 512 words (`main.c` and `.ioc`). Not tested: DHCP behind the RUTM51, link loss
during polling, power cycling, long-duration operation.

| Part | Where | Notes |
|---|---|---|
| Page packing | `tools/make_res.py` → `Core/Src/res.c` | gzip of every file in `web/`, stored as `<name>.gz` in the CycloneCommon resource format (`resource_manager.h`). Deterministic output; `res.c` is committed |
| HTTP server | `Core/Src/web_server.c` | CycloneTCP HTTP server, 2 connections, port 80, default document `index.html`. `GET /api/status` builds JSON (2 KB static buffer, mutex). Other `/api/*` return 501. Static files come from `res.c` via `resGetData` with gzip |
| CycloneTCP options | end of `config/net_config.h` ("SmartSwitch project overrides") | `HTTP_SERVER_GZIP_TYPE_SUPPORT`, `HTTP_SERVER_MAX_CONNECTIONS 2`, buffer 1024, stack 700 words. Re-check after CubeMX regeneration |
| Graphs | `pq_history.c`, `web_server.c` | `GET /api/waveform` (one cycle V/I), `GET /api/history[?n=N]` (binary `PQH1`, RAM 24 h minute history), `GET /api/history?range=24h\|7d\|30d\|90d\|1y\|5y` (binary `PQH2` from flash; `1y`/`5y` from the hourly ring, 0.12.3), Quality tab; see `docs/ac-quality.md` and `docs/remote-link-protocol.md` 9.4 |
| Power quality | `power_quality.c` | `acq.pq` (frequency, THD/harmonics, P/S/Q/PF, energy, supply events, contact check, `ct_reversed`), see `docs/ac-quality.md` |
| Power / Supervisor (Phase 4) | `power.c`, `supervisor.c`, `boot.c` | `power.{mode, mode_age_s, eth_rail, amc_rail, transitions, eth_resume_fail, reason}`, `net.powered`, `sys.{reset_count, safe_mode, watchdog.lost, watchdog.hb_ms}` (see `docs/phase4-power.md`). On battery the board turns ETH off, so the page is unreachable until 24 V returns |
| ADC owner | `Core/Src/acquisition.c` (Phase 3) | replaced `adc_raw.c`. `vbat` = 1 s mean with `state`/`age_ms`; `acq` = `{running, restarts, missed, cycles, cal, ct:{state, ma, dc_raw}, ac:[{state, v_x10}]}`, numbers are `null` unless `state` is `VALID` (see `docs/phase3-acquisition.md`) |
| MAC | `eth_probe.c` `macFromUid` | `02:xx:xx:xx:xx:xx`, FNV-1a 64 of the 96-bit UID. Logged at boot and shown on the page |
| IP | `eth_probe.c` | DHCP; if no lease within 10 s, static `192.168.0.223/24` is added in a second address slot (from the default task, not inside the CycloneTCP callback). Since 0.13.1 the DHCP client never stops: a lease that arrives later (router booted after the board, or after a battery-mode Ethernet resume) is used and the fallback removed; before 0.13.1 the fallback stayed until reboot |
| Heap | `FreeRTOSConfig.h` + `.ioc` | `configTOTAL_HEAP_SIZE` 32 KB → 48 KB. Static RAM (data+bss+heap) ≈ 105 KB of 128 KB |
| TCP echo test | `tcp_echo_test.c` | kept in the tree but no longer started |

Not in this phase: login, relay commands, network settings, firmware update (the page
tabs for them stay disabled or show "not available on this firmware").

### Updating the page

1. Edit `F407_smartswitch/web/index.html` (preview it directly in a browser: mock data,
   password `demo`).
2. `python tools/make_res.py`
3. Build and flash. Commit `web/index.html` and `Core/Src/res.c` together.

New `.c` files need the CubeIDE-generated makefiles refreshed: build once in the IDE (or
headless: `stm32cubeidec -application org.eclipse.cdt.managedbuilder.core.headlessbuild
-data <workspace> -import <project dir> -build F407_smartswitch/Debug`).

### Bench test

1. Direct cable to the PC (`192.168.0.222/24`): after ~10 s the log shows
   `ETH: no DHCP lease ..., static fallback 192.168.0.223/24`; open `http://192.168.0.223/`.
2. Behind the RUTM51: the log shows `ETH: address <ip> (DHCP)`; create a static lease for
   the logged MAC.
3. Watch `sys.heap_min` and task `stack_free` on the page while it polls for several minutes
   with two browser tabs open.
4. Toggle 24 V and read `Vin_Detect` / `eFuse_iLim` live (open item H2).
