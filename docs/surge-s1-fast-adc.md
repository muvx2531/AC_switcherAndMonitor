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
| OUT_OF_RANGE | rail on any sample | rail checked on every **fast** sample (`railBits`), CT only on rank 5 (not VBAT) |
| CT phase correction | rank delay 492 cycles | `ACQ_RANK_CYCLES` 27 |
| Harmonics, P | DFT bins | bins divided by the boxcar gain sin(pi k/128) / (20 sin(pi k/2560)) (h25: 0.938) |
| `synced` tolerance | 0.02 Hz | 0.03 Hz (TIM8 ARR step 0.04 Hz at 50 Hz) |
| A late DMA interrupt (HT and TC both set) | — | treated as a DMA error -> bounded restart (`ACQ: restart`) |

`decimate()` is built with `__attribute__((optimize("O2")))` because the app is a -O0 Debug build.
Serial log once a minute: `ACQ: fast isr avg .. max .. cyc, .. calls/min, load .. %, fs .. mHz`
(bench diagnostics; expected ~48,000 calls/min).

Build: Debug, text 253,424 / data 15,128 / bss 178,412 (fits; `fastBuf` 0x1900 B).

## Bench test (not done yet)

Needs a board with AMC3330, 230 V AC on the lines, the 70 W fan on one channel, and the same
board measured first with 0.9.0 (baseline) and then with S1. Read-only except the tester's relay
test (OFF energizes a coil: owner's OK first).

| Check | Pass |
|---|---|
| Line V, 4 channels, 60 s average | within ±0.2 V of 0.9.0 |
| Frequency, `synced` | same value, `synced` true most windows |
| V THD, harmonics | within ±0.1 % (absolute) |
| P, PF with the fan | P within ±1 %, PF within ±0.01 |
| CT mA | within ±2 % |
| VBAT mV | within ±1 % (risk: 15-cycle sampling of the ~37 kOhm divider) |
| `acq.restarts`, `missed_halves` | no increase over 10 min, also during a FOTA upload |
| ISR load (serial) | < 10 %, max cycles < 1.25 ms (210,000 cycles) |
| Tester app full run | PASS as with 0.9.0 |

Fallbacks if a check fails: VBAT/CT inaccurate -> longer sampling on rank 5 pair only, or 28 cycles
everywhere with ACQ_DECIM 16; THD drift -> check sync error first.
