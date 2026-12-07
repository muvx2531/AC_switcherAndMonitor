# Surge S1: fast ADC stream + decimation

Branch `feature/surge-s1-fast-adc`, 2026-12-05. Design: [surge-detection-design.md](surge-detection-design.md)
section 2 (D1). S1 changes only how samples are taken; everything after the 6.4 kHz stream
(RMS, PQ, THD, P/PF, energy, waveform, history, API, web) is unchanged.

## What changed

| | 0.9.x (`ACQ_FAST 0`) | S1 (`ACQ_FAST 1`, default) |
|---|---|---|
| Trigger | TIM3 TRGO, 128 x f (6.4 kHz) | **TIM8** TRGO, 128 x f x 20 (~128 kHz), TIM8 168 MHz, ARR ~1311 |
| Sampling time | 480 cycles | **15 cycles** (27 cycles/rank, 5 ranks = 6.43 us) |
| DMA | DMA2 Stream0 -> `buf` (2 x 64 samples) | DMA2 Stream0 -> `fastBuf` (2 x 160 sequences, 6.4 KB SRAM), interrupt ~800/s |
| 6.4 kHz samples | straight from the ADC | DMA interrupt `decimate()` averages 20 sequences -> `buf`, task notified per 64-sample half (100/s as before) |
| OUT_OF_RANGE | rail on any sample | rail checked on every **fast** sample (`railBits`, Cortex-M4 `UQSUB16`), CT only on rank 5 |
| VBAT (PC3) | ADC2 rank 5, mean of 6400 samples | **ADC3**, 16 software-started conversions of 480 cycles once per second; ADC2 rank 5 repeats N1 (converting the ~36 kOhm divider at 128 kHz read it 2 % low) |
| CT phase correction | rank delay 492 cycles | `ACQ_RANK_CYCLES` 27 |
| Harmonics, P | DFT bins | bins divided by the boxcar gain sin(pi k/128) / (20 sin(pi k/2560)) (h25: 0.938) |
| `synced` tolerance | 0.02 Hz | 0.03 Hz (TIM8 ARR step 0.04 Hz at 50 Hz) |
| A late DMA interrupt (HT and TC both set) | — | treated as a DMA error -> bounded restart (`ACQ: restart`) |

`decimate()` is built with `__attribute__((optimize("O2")))` because the app is a -O0 Debug build.
Serial log once a minute: `ACQ: fast isr avg .. max .. cyc, .. calls/min, load .. %, fs .. mHz`
(bench diagnostics; expected ~48,000 calls/min).

Build: Debug, text 253,424 / data 15,128 / bss 178,412 (fits; `fastBuf` 0x1900 B).

## Bench test 2026-12-05 (lot board MAC 02:81:B4:37:64:89, AMC3330, 230 V AC, 70 W fan, via FOTA)

Averages of 30–40 polls (2 s) per run. "0.9.0" = the board before the change; "slow" = this branch
built with `ACQ_FAST 0` (0.10.99), installed between two fast runs (A/B on the same board, minutes apart).

| Value | 0.9.0 | slow (ACQ_FAST 0) | fast 0.10.1 | Result |
|---|---|---|---|---|
| V1 / V2 / V3 / V4 | 229.66 / 229.82 / 230.06 / 229.82 | 229.68 / 229.81 / 230.08 / 229.83 | 229.61 / 229.86 / 230.10 / 229.87 | ✅ within 0.05 V |
| f, synced | 49.981, 100 % | 49.961, 100 % | 49.959, 100 % | ✅ |
| V THD % | 0.49 | 0.49 | 0.43 | ✅ −0.06 |
| CT mA | 581.9 | 582.1 | 579.6 | ✅ −0.4 % |
| S VA | 133.6 | 133.7 | 133.1 | ✅ |
| VBAT mV | 6729 | 6730 | 6732 | ✅ (0.10.0 with VBAT on ADC2: 6592, −2 %) |
| **P W** | 66.8 | 65.6 | 67.3 | ⚠️ **+2.5 %** vs slow |
| **PF** | 0.500 | 0.491 | 0.505 | ⚠️ **+0.014** |
| **I THD %** | 159.0 | 162.5 | 155.0 | ⚠️ **−7.5 points** |
| `acq.restarts` | 0 | 0 | 0 (also during a FOTA upload) | ✅ |
| DMA interrupt (serial) | — | — | avg 15,400 / max 17,300 cycles, 48,000 calls/min, **load 7.3 %** (0.10.0 without SIMD: 9.5 %) | ✅ max 0.1 ms of the 1.25 ms budget |

P, PF and I THD differ systematically between slow and fast on the same board and load (V, I rms
and S agree). The fan current is very distorted (I THD ~160 %). Likely causes, not yet proven:
the fast stream averages 20 samples (less aliasing of current harmonics above 3.2 kHz into
h2–h25 than 0.9.x), and the CT is now sampled 5 us after the reference line instead of 94 us,
so the CT phase correction is 20x smaller. Which one is right would need a reference power meter.

**Accepted as a known difference (owner, 2026-12-05):** P/PF/I THD are indicative values and
this accuracy is not critical, so no reference-meter check is required. The fast readings are the
new baseline; `ACQ_FAST 0` stays available if a comparison is ever wanted.

## Tester app full run 2026-12-05 (same board, report `0281B4376489_20261205-175946`)

Production tester with `--release 0.10.1` (new option; default stays 0.9.0), full run: ST-LINK
flash of the local `releases/0.10.1`, relay test, cold power cycle without the jumper, visual
check, 90 s soak. **PASS, no fails, no warnings.** Relay OFF/ON on all four channels OK
(OFF 0.6–3.0 V, ON 229.8–230.0 V), `ct_load` found the load on CH1 (572 mA -> 13 mA when OFF),
AC 229.6–230.1 V at 50.038 Hz, CT 572 mA / P 65.8 W / PF 0.50, battery 6678 mV, watchdog gap
201 ms, soak 45/45 polls with no restart.

## Soak attempt 1, 2026-12-05 18:02 -> 12-06 10:26 (fan unplugged, 220 V + 24 V on) — not valid

The event log shows four watchdog resets (reset cause PIN, uptime from 0) overnight: 20:45, 21:15,
01:34 and 08:18. The ST-LINK V3 (which is also the COM3 debug UART) stayed connected to the board
while the laptop was switched off and taken away. Bench checks on 12-06:

- Cutting the 220 V AC (several times, 24 V on): an `INTERRUPTION` event, **no reset**.
- Unplugging the ST-LINK USB from the laptop and plugging it back, twice: **one PIN reset per
  cycle** (10:46:47 and 10:48:15), the same pattern as at 10:26, when the laptop was switched on.

So an ST-LINK whose USB side changes power resets the board through NRST. The overnight resets
are most likely the same thing (an unpowered ST-LINK on NRST), but that isn't proven. Repeat
the soak with the ST-LINK cable removed **at the board** and judge it from the event log
(no BOOT event after the start).

Soak attempt 2 started 2026-12-06 10:50 on 0.10.1, ST-LINK removed at the board (event_seq 116).

## 0.10.2 (web only, 2026-12-06)

Quality tab harmonic charts: every order 2–25 labelled, a second axis row in Hz (order × measured
frequency), and h1 (≈ RMS / sqrt(1 + THD²)) with THD in each chart title. No firmware logic change.
Install after soak attempt 2 ends (installing reboots the board).

Not done yet: 24 h soak (attempt 2), then install 0.10.2 and check the Quality tab.
