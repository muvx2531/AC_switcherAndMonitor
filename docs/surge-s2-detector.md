# Surge S2: detector, classification, counters (RAM)

Branch `feature/surge-s1-fast-adc`, 2026-12-06. Design: [surge-detection-design.md](surge-detection-design.md)
sections 3–5 (D2–D8). S2 keeps everything in RAM; S3 adds flash chip 2 storage.

## Firmware

| Part | Where |
|---|---|
| Per-fast-sample detector (400 V threshold, hold 10 ms, stuck 2 ms, max 1 s), CT-only spike | `acquisition.c` `surgeHalf()` (DMA interrupt, O2) |
| Enable mask (AMC fitted, rail on + 1 s, DIAG high per line), record queue, CT-spike dip filter | `acquisition.c` `surgeService()` |
| Classification (surge / switching / cm_suspect / test), origin, level, MOV charging, wear (D8) | `surge.c` |
| Switching window: `Surge_NoteSwitch()` before every PCA9536 latch write | `control.c` |
| `/api/status` `surge` block, `GET /api/surge?n=` | `web_server.c` |
| Serial `SURGETEST` (315 V threshold for 20 halves; event flagged test, not counted) | `debug_protocol.c` |
| Quality tab "Surge detection" card | `web/index.html` |

### 0.11.1: serial receiver restart

Any UART error (e.g. plugging in the ST-LINK cable) used to stop the serial command interface
until a reboot ("reboot required", since 0.9.0). The RX DMA is now restarted.

### 0.11.2: CT-only spike at an AC dip

Cutting or restoring the AC puts the CT on an ADC rail for one half (fan inrush, contact arcing),
which was reported as `cm_suspect`. A CT-only record is now held 300 ms and dropped (counted
`ignored`, log `SURGE: ignored CT spike at an AC dip`) when the supply was below the sag
threshold from 1 s before it until then.

## Bench test 2026-12-06 (lot board MAC 02:81:B4:37:64:89, 230 V, 70 W fan on CH1, via FOTA)

| Test | Result | |
|---|---|---|
| Detector on all lines, no load change | enabled, lines F, no events; ISR load 8.8 % (avg 18.5k cycles) | ✅ |
| `SURGETEST` | event `test`, L1, incoming, lines F, 332 V, not counted | ✅ |
| AC cut/restore x3 on 0.11.1 (24 V on) | 3 INTERRUPTION, 0 surge, **2 false cm_suspect** (CT spike) | ❌ -> 0.11.2 |
| AC cut/restore x4 on 0.11.2 | 4 INTERRUPTION, 0 surge, 0 cm_suspect, 2 ignored CT spikes | ✅ |
| Relays OFF/ON CH1..CH4 one by one, then all four | no voltage event; CH1 ON (fan restart) CT spike -> `switching` (level 0); all four ON -> CT spike ignored (dip); `blind_s` 6 while all OFF | ✅ |
| `/api/surge`, `/api/status` surge block | as documented | ✅ |

A CT-only spike classified `switching` has level 0, so it adds to the switching total but not to
`by_line_switching`.

S3 (storage on chip 2, remote events), the tester full run and the 24 h soak were done afterwards: see `surge-s3-storage.md`.
