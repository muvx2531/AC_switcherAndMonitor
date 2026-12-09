# Surge S3: storage, rate limit, remote events, chip 1 layout 2

Branch `feature/surge-s1-fast-adc`, 2026-12-06. Design: [surge-detection-design.md](surge-detection-design.md)
sections 7, 7.1, 7.2, 8 (D5, D6). Builds on [surge-s2-detector.md](surge-s2-detector.md).

## Surge partition on flash chip 2 (0.12.0)

| Address (chip 2) | Size | Content |
|---|---|---|
| 0x300000 | 4 KiB | superblock "SSSG" v1 |
| 0x301000 | 64 KiB | counter checkpoints: 256-byte records (`SurgeCounters` + seq + CRC), ring of 16 sectors |
| 0x320000 | 1 MiB | events: 32-byte records (~32,000), ring |

- The partition is created only if 0x300000–0x41FFFF is blank (first 32 bytes of every sector);
  anything else -> `UNFORMATTED`, never written. Chip 1 problems don't affect it, and `STFORMAT`
  and FOTA never touch it (the bootloader and FOTA use chip 2 below 0x202000 only).
- The design said "counters A/B". The checkpoint ring keeps every older copy instead. A damaged
  newest record falls back to the one before.
- Checkpoint: at most once a minute when counters changed; hourly when only blind time, ignored
  or lost changed; right away when the board wear level rises or after a boot replay.
- Boot (`Surge_Restore`, before the storage task and the Acquisition start): load the newest
  checkpoint, then count every event stored after its `last_seq` again (a power cut between
  an event and the next checkpoint loses nothing), then fill the 16-event RAM list.
- Self-test events (`SURGETEST`) are stored and copied to the event log (0.12.1), flagged
  `test`. They are never counted, not rate limited, and never add MOV wear. This lets the
  production tester check the whole chain. It is a change from S2, where tests got seq 0.
- Rate limit: 20 stored events per line and minute (bucket = lowest line of the event, CT-only
  spikes in their own bucket). The rest are counted. One `collapsed` record (count + lines)
  follows when the minute is over. If power is cut before the next checkpoint, those collapsed
  counts are lost (at most one minute).
- Downgrade: none needed. Older firmware ignores chip 2 above 0x202000.

## Remote link and event log

Every stored surge event is also logged on chip 1 as `ST_EV_SURGE` (a = peak_dv << 16 | seq & 0xFFFF,
b = mask | negative << 4 | level << 8 | type << 11 | origin << 14 | on << 16 | movs << 20 | cm << 25,
c = t_over << 16 | t_clip). Wear level changes are logged as `ST_EV_SURGE_WEAR`. The remote link sends them as `SURGE` /
`SURGE_WEAR` events ([remote-link-protocol.md](remote-link-protocol.md) 6.2), and the web events
list shows them. The `surge` block is part of `status` (design D6 called it `acq.surge`; it is
top-level `surge`, the same object as `/api/status`).

## Chip 1 layout 2 (0.12.2)

| Address (chip 1) | Layout 1 (≤ 0.12.1) | Layout 2 |
|---|---|---|
| 0x020000 | event log 1 MiB | left as is (reserved) |
| 0x520000 | — | event log 4 MiB (131,072 records) |
| 0x920000 | — | hourly PQ history 2 MiB (65,536 records, ~7.5 years; written since 0.12.3) |

The other partitions don't move. A layout 1 board boots with the old log mounted, read-only, and
reports `MIGRATING`. The storage task then copies the log sector by sector (oldest first, raw
records with their CRC, read back and compared). The layout 2 superblock is written as the last
step; a power cut before it restarts the copy at the next boot. New requests wait in the
queue, and reads keep working. Two failed attempts give `FAULT`; it is retried at the next boot.
`STFORMAT` uses 64 KiB block erase over the layout 1 and 2 partitions.

**No downgrade below 0.12.2:** older firmware sees the layout 2 superblock as foreign data
(`UNFORMATTED`). This applies to a FOTA rollback too. Recover with serial `STFORMAT`; the surge
data on chip 2 is kept.

## Bench tests 2026-12-06 (lot board MAC 02:81:B4:37:64:89, via FOTA)

| Test | Result |
|---|---|
| 0.12.0 first boot | surge partition created, READY; chip 1 events kept | ✅ |
| CH1 OFF/ON x3 (coils, owner OK) | no CT spike this time -> no event (nothing to store) | — |
| 2 x `SURGETEST` (0.12.1) | surge seq 1–2 on chip 2, event log #177–178 (`ST_EV_SURGE`) | ✅ |
| Reboot (FOTA reinstall) | seq continues at 2, recent list back, replay wrote checkpoint 1 | ✅ |
| Full power cut (24 V + AC, ~10 s) | reset cause POWER_ON, `restored: true`, seq 2, events intact | ✅ |
| 0.12.2 migration from layout 1 | 191 events, 2 sectors in 3.4 s, seq continues (191 -> 193), config / energy / history kept, boot watchdog gap 201 ms | ✅ |
| Tester (simulator): `migrating`, `migrate_fail`, `surge_unformatted` faults | PASS after waiting / FAIL with the reason / FAIL | ✅ |
| Tester full run on hardware, `--release 0.12.2` (report `0281B4376489_20261206-131504`) | **PASS**, no fails: ST-LINK flash, relay OFF/ON all 4, cold power cycle, 120 s soak. `storage_ready`: layout 2, surge READY seq 2. Surge data kept through flash + power cycle (`restored: true`). The relay test made no surge events (no CT spike). heap_min 5096 (0.10.1 tester run: 11376; watch it in the soak) | ✅ |
| 0.12.3 hourly PQ: first record at the first RTC hour change after boot | `hourly_records` 1, `/api/history?range=1y` returns 1 entry | ✅ |
| **24 h soak on 0.12.3**, 2026-12-06 13:26 -> 12-07 13:37 (24.2 h), ST-LINK removed at the board, **DIS_WDT jumper still fitted**; ~13 mA overnight, ~0.6 A load at the start and end | **not valid (found 2026-12-08):** the serial log has `SUP: stopped kicking watchdog (heartbeat_lost: control)` at 13:58 (minute 32) and `watchdog.phase` stayed `heartbeat_lost`; with the jumper fitted the board did not reset. Without the jumper the board reset 5 times in 17 h. Cause: supervisor tick race, fixed in 0.12.4 (`docs/architecture/tasks/supervisor.md`). Otherwise: no reboot (uptime continuous, `reset_count` 1, event_seq stayed 221: no BOOT event), heap_min 5096 flat for 24 h, watchdog max gap 203 ms, acq restarts / missed 0, storage and surge write_errors 0, 24 hourly records (one per hour), 0 surge events (load plug in / out made no false event) | ❌ |

Not tested yet: power cut **during** a migration (needs a layout 1 board with a large log: the
copy takes ~4 s per 1,000 events). Rate limit and `collapsed` records were checked by code review
only. A storage write during a FOTA upload (same SPI bus) has not been tested either. Surge
wear-table values are placeholders until the S4 surge-generator calibration.

## Hourly PQ history (0.12.3)

`pq_history.c` folds each saved minute into an hourly entry per RTC hour (mean of each field,
lowest `v_min`, highest `v_max`; a field with no data stays `INT16_MIN`). The hour is saved
(`Storage_SaveHour`, rtc = last second of the hour) when the first minute of the next hour
arrives, so the record lags up to one minute. Only with a trusted RTC (`Boot_RtcKept`); an RTC
step backwards drops the open hour; the hour open at a reset is lost. Records are the same
32-byte `HistRec` as the minute ring, in their own ring at 0x920000 (`Q_HOUR`), counted in
`storage.hourly_records`. `GET /api/history?range=1y` (12 h buckets) and `range=5y` (3-day
buckets) read this ring; see `docs/ac-quality.md`. Wear: one write an hour, a full wrap every
~7.5 years.

## Tester (`Production/tester`, not in git)

`storage_ready`: waits for `READY` (or `MIGRATING` up to 180 s, operator told not to cut power).
It then checks `storage.layout == 2`, `storage.surge.state == READY`, and that `event_seq` is not
lower than in the board's previous register row. The register has a new column, `event_seq`.
`sim.py` adds the faults `migrating`, `migrate_fail` and `surge_unformatted`.

**Soak again on 0.12.4** (supervisor fix), 2026-12-08 09:23 -> 12-09 10:14 (24.85 h), DIS_WDT jumper
**removed**, ST-LINK removed at the board: no reset, `watchdog.phase` `run` in every poll, event log
unchanged (no BOOT), storage and surge write errors 0, 0 surge events, heap_min 4,952 B flat. **PASS.**
