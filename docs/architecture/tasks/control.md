# Control task

## หน้าที่
เป็นเจ้าของสถานะรีเลย์ทั้ง 4 ช่อง และเป็น**คนเดียว**ที่เขียน PCA9536 ได้ ทำตาม invariants
I1–I5 ใน [README](../README.md) รับคำสั่งจากทุก adapter แล้วรายงานสถานะจริง

## Owns
| Resource | หมายเหตุ |
|---|---|
| PCA9536 (I2C1 `0x41`) output/config register | ผ่าน driver [i2c-bus](../drivers/i2c-bus.md) + `pca9536.c` IO0..3 = CH1..4, LOW = coil OFF = โหลด ON |
| Relay state machine, pending power-cycle timers | — |
| ring ของ outcome (8–16 รายการ) | — |
| การตอบสนองต่อ EXTI3 (PB3) | ISR ส่ง notification มาที่ Control โดยตรง ส่วนสถานะ `coil_supply` ระยะยาวเป็นของ Power |
| BKP slot `pending_restore` | ดู [bkp-rtc](../drivers/bkp-rtc.md) |

## Input
| จาก | ช่องทาง | เนื้อหา |
|---|---|---|
| Network, Diagnostics, Local UI | คิวคำสั่ง (`Control_Submit`) | `ControlRequest` |
| EXTI3 ISR | task notification bit `SUPPLY_EDGE` | ปลุกให้ตรวจ PB3 |
| Power | task notification bit `SUPPLY_STATE` + snapshot | `coil_supply` ที่ยืนยันแล้ว, power mode |
| Acquisition | `Acquisition_GetSnapshot()` (Control ดึงเอง) | แรงดัน RMS ต่อช่อง, DIAG, validity |

## Output
- `Control_GetSnapshot()` และ `Control_GetOutcome(request_id)`
- event ไปที่ Storage (เปลี่ยนสถานะ, ปฏิเสธคำสั่ง, กฎ (ค) ทำงาน, glitch, fault)
- heartbeat ไปที่ Supervisor

## API
```c
typedef enum { CTRL_SET_ON, CTRL_SET_OFF, CTRL_POWER_CYCLE, CTRL_CANCEL_CYCLE } CtrlType;
typedef enum { SRC_WEB, SRC_SERIAL, SRC_LOCAL, SRC_SYSTEM } CtrlSource;

typedef struct {
    CtrlType   type;
    uint8_t    channel_mask;   /* bit0..3 = CH1..4 */
    uint16_t   duration_s;     /* POWER_CYCLE: 1..600, 0 = default 10 s */
    CtrlSource source;
} ControlRequest;

CtrlSubmitResult Control_Submit(const ControlRequest *req, uint32_t *out_request_id);
bool             Control_GetOutcome(uint32_t request_id, CtrlOutcome *out);
void             Control_GetSnapshot(ControlSnapshot *out);
```
- `Control_Submit` คืน `ACCEPTED`, `BUSY` (คิวเต็ม) หรือ `REJECTED` + เหตุผล:
  `NO_COIL_SUPPLY` (POWER_CYCLE ตอนไม่มี 24 V; SET_OFF ถูกยอมรับตั้งแต่ 0.13.0), `STATE_UNKNOWN` (I2C fault ตาม I3),
  `INVALID` (mask = 0, duration นอกช่วง)
- `request_id` ออกโดย Control (นับขึ้น) การกันคำสั่งซ้ำจาก browser เป็นหน้าที่ของ Network
- outcome: `PENDING → APPLIED | FAILED | SUPERSEDED | UNKNOWN`
- "รับคำสั่งแล้ว" ไม่ได้แปลว่ารีเลย์ทำงานแล้ว

### Snapshot ต่อช่อง
| Field | ความหมาย |
|---|---|
| `latch` | ค่าที่อ่านกลับจาก PCA |
| `effective` | `ON / OFF / UNKNOWN` จาก latch + `coil_supply` |
| `contact` | `CONFIRMED / INFERRED / UNKNOWN` + flag `STUCK`, `NC_FAIL` |
| `cycle_remaining_s` | 0 = ไม่มี power-cycle ค้าง |
| `last_source`, `last_change` | ใครสั่งล่าสุด เมื่อไร |

ส่วนรวม: `coil_supply`, สุขภาพ I2C, `glitch_count`, ผลจากการตรวจตอน boot

## กฎและ state

### คำสั่ง (S5-1 … S5-5)
- `SET_OFF`: latch HIGH ค้าง
- `SET_ON`: latch LOW
- `POWER_CYCLE`: latch HIGH → รอ duration → latch LOW เขียน `pending_restore` ก่อนเขียน latch
- `CANCEL_CYCLE`: latch LOW ทันที ล้าง pending
- **Supersede (S5-3)** คำสั่งใหม่บนช่องที่กำลัง cycle: `SET_ON` จบ cycle ทันที, `SET_OFF` เปลี่ยนเป็น OFF ค้าง
  (ไม่ต้องเขียน latch, ล้าง pending), `POWER_CYCLE` เริ่มนับใหม่โดยไม่ให้โหลดติดระหว่างกลาง
  คำสั่งเดิมเป็น `SUPERSEDED`
- ทุกการเขียน PCA เป็น masked read-modify-write แล้วอ่านกลับ ถ้าอ่านกลับไม่ตรงหรือ error → `UNKNOWN`
- ตอนนี้ใช้ "คำสั่งล่าสุดชนะ" กับทุก source ส่วนกฎ local/remote ดู [open-items D1](../open-items.md)

### `pending_restore` (S1-3)
ลำดับเขียน: ลบ magic → เขียน `{channel_mask, duration_s, request_id}` + CRC → เขียน magic
ลำดับล้าง: ลบ magic ก่อน

ตอน boot หลังอ่าน PCA (I1):
| สภาพที่พบ | ทำอะไร |
|---|---|
| ไม่มี magic หรือ CRC ผิด | ไม่มี pending |
| PCA ขาเป็น input (เพิ่งได้ไฟใหม่) | ล้าง pending (ช่องนั้นจบที่ ON: BKP9R ถือว่า power-cycle = ON) |
| PCA เป็น output และ latch ของช่องนั้น HIGH | ทำ restore ต่อ **หลังจาก boot ไปครบ duration** (ไม่พึ่ง RTC) |
| PCA เป็น output แต่ latch LOW แล้ว | ล้าง pending, บันทึก event |

### สถานะที่จำไว้: BKP9R (S8-1, 0.13.0)
- BKP9R = `0x524C` (16 bit บน) | `~mask` (bit 4–7) | `mask` (bit 0–3), mask = ช่องที่คำสั่งค้างเป็น OFF
  (latch HIGH; ช่องที่กำลัง power-cycle นับเป็น ON)
- Control เขียนตาม latch ทุกรอบ loop (เขียนเมื่อค่าเปลี่ยน) **เฉพาะเมื่อขา PCA เป็น output** และ boot reconcile เสร็จแล้ว
- ตอน boot (`main.c` ก่อน `Control_Start`): `Control_BootRetainedOffMask()` อ่าน BKP9R แล้ว
  `PCA9536_InitOutputsKeepState(before, after, preload)` ใส่ค่า preload ให้**เฉพาะขาที่ยังเป็น input**
  ขาที่เป็น output อยู่แล้วคง latch ของตัวเอง (I1)
- ผลตอน boot อยู่ใน `control.retain_note` และถ้าขาเคยเป็น input บันทึก event `ST_EV_RETAIN` (17)
  `a` = mask ที่คืนเป็น OFF, `b` = ขาที่เป็น input, `c` = 1 ถ้า BKP9R ถูกต้อง

| `retain_note` | ความหมาย |
|---|---|
| `relay state kept by the expander (battery)` | PCA ยังมีไฟ ใช้ latch เดิม |
| `expander lost power: OFF restored from backup register` | PCA ลืมค่า คืนค่าจาก BKP9R แล้ว |
| `expander lost power: backup register says all ON` | PCA ลืมค่า BKP9R ถูกต้องและทุกช่อง ON |
| `expander lost power, no saved state: all ON` | PCA และ BKP9R ลืมค่าทั้งคู่ (ถ่าน CR1220 หมดหรือถูกถอด) |
| `expander not read at boot: state unknown` | อ่าน PCA ไม่ได้ (I3) |

ทดสอบบนบอร์ด MAC 02:B5:94:92:7F:2F, 2026-12-10, 0.13.0: (1) ตัด 220 V แบตต่ออยู่ → CH3 OFF คงอยู่ บอร์ดไม่รีบูต;
(2) ไม่มีแบต → บอร์ดบูตใหม่ ขา PCA เป็น input ทั้ง 4 ช่อง CH3 คืนเป็น OFF จาก BKP9R (event 17 a=4 b=15 c=1);
(3) ไม่มีไฟทุกแหล่งและถอด CR1220 → ทุกช่อง ON (event 17 a=0 b=15 c=0); (4) ตัด 220 V ระหว่าง power-cycle 60 s
ของ CH3 → cycle จบที่ ON (event `RULE_C` CH3) ✅ ทุกข้อ

### กฎ (ค): 24 V หาย (S2-2 → S8-1, S4-2)
```
EXTI3 ISR: ปิด EXTI3 ชั่วคราว → notify Control (SUPPLY_EDGE) และ Power
Control:
  อ่าน PB3 ทุก 0.5 ms นาน T_CONFIRM_LOSS (เริ่ม 2–3 ms, ค่าจริงจาก open-items H4)
    กลับมามีไฟระหว่างนั้น → glitch_count++, ไม่ทำอะไร
    ไม่มีไฟตลอดช่วง     → (0.13.0) เขียน latch LOW เฉพาะช่องที่กำลัง power-cycle, ล้าง pending_restore,
                           event ST_EV_RULE_C (ระบุช่องนั้น); ช่องที่สั่ง OFF ค้างไว้คง latch HIGH
  เปิด EXTI3 อีกครั้ง
Polling สำรอง: อ่าน PB3 ทุก 20–50 ms และตอน boot ถ้าพบว่าไม่มีไฟ → เข้าขั้นตอนยืนยันเดียวกัน
I2C เขียนไม่สำเร็จ → retry จนสำเร็จ (PCA ยังมีไฟจากแบต) สถานะเป็น UNKNOWN จนกว่าจะอ่านกลับได้
```
- เป้า latency ≤ 10 ms จาก PB3 เปลี่ยนจนเขียน latch เสร็จ (เลวร้ายสุด: รอ OLED chunk ≤ 3 ms + I2C ~0.1 ms)
- กฎนี้มีความสำคัญเหนือคิวคำสั่งปกติ ใช้ notification bit ไม่ผ่านคิว
- ขา 24 V กลับ (ยืนยัน 100–500 ms) ไม่ต้องเขียน PCA เพราะ latch เป็น LOW อยู่แล้ว แค่กลับมารับ SET_OFF/POWER_CYCLE ได้
- known limitation: ไฟดับสั้นกว่าเวลาที่เขียนทัน โหลดจะดับต่อตามพฤติกรรมเดิม

### Contact feedback (S2-4, S5-4)
| coil (latch และไฟ) | VAClineX | ผล |
|---|---|---|
| ไม่มีไฟ | มี | ปกติ ON (`CONFIRMED`) |
| ไม่มีไฟ | ไม่มี (ทุกช่องที่ coil ไม่มีไฟ) | AC ขาเข้าหาย (`INFERRED`) |
| ไม่มีไฟ | ไม่มี (ช่องเดียว) | `NC_FAIL` หรือ AMC เสีย (ดู DIAG) |
| มีไฟ | ไม่มี | ปกติ OFF (`CONFIRMED`) |
| มีไฟ | มี | `STUCK` |
| coil มีไฟทุกช่อง | — | ไม่รู้ว่า AC ขาเข้ามีหรือไม่ |

- หลังสั่งรีเลย์ รอ verification window **200 ms** ก่อนตัดสินว่าไม่ตรง ระหว่างนั้น `contact = UNKNOWN`
- ข้อมูลจาก Acquisition ที่ stale/invalid หรือ DIAG low → `UNKNOWN` ห้ามสรุป

## เวลา
- priority สูงสุดในกลุ่ม application
- block บนคิว + notification ด้วย timeout เพื่อทำ polling PB3 และ timer ของ power-cycle
- ห้ามรอ flash หรือ network

## เมื่อเกิด fault
- I2C error/timeout → ขอ recovery จาก driver แล้ว**อ่านกลับเท่านั้น** (I3) สถานะเป็น `UNKNOWN` จนกว่าจะอ่านได้
- recovery ไม่สำเร็จ N ครั้ง → แจ้ง Supervisor แต่ยังพยายามต่อเป็นระยะ
- Network/logger เสีย ห้ามทำให้รีเลย์เปลี่ยน

## การทดสอบ (gate ของ Phase 2)
- unit test บน PC สำหรับ logic ล้วน (ถ้าตกลงตาม [open-items D5](../open-items.md)): supersede, pending 3 กรณี, กฎ (ค), ปฏิเสธคำสั่ง
- วัด latency กฎ (ค) ด้วย scope จาก PB3 ถึงขา IO ของ PCA ≤ 10 ms
- reset ระหว่าง power-cycle ทั้ง 3 กรณี, PCA ได้ไฟใหม่ → โหลดติดทุกช่อง และไม่มีการคืน OFF
- ตัด 24 V ระหว่าง power-cycle และระหว่าง OFF ค้าง → ไฟกลับแล้วโหลดติด
- I2C fault injection (ช็อต SDA) → ไม่มีการเขียน PCA จนกว่าจะอ่านกลับได้
- ทดสอบกับโหลดจริงเฉพาะตามขั้นตอน bench ที่ตกลงกันแล้วเท่านั้น

## ค้างอยู่
open-items H1, H2, H4, H5, D1, D2

## Soak 0.13.1 (5 cabinets, field wiring)
FOTA to 0.13.1 on cabinets st002–st006 on 2026-12-11 14:58–15:04, read again on 2026-12-12 15:17
(uptime 87,277–87,638 s, 24.2–24.3 h). CH3 OFF on every cabinet since 2026-12-11 ~15:24 (owner's order),
so the BKP9R mask held a real OFF channel during the soak.

| check | result (all 5) |
|---|---|
| reset | none since FOTA: `reset_count` 1 (SOFTWARE = FOTA), no new BOOT event |
| watchdog | phase `run`, `lost` null, max gap 202–205 ms, no WATCHDOG event |
| heap_min | 4,616 B (cab 2) / 4,808 B (others), unchanged since 2026-12-11 |
| relay | ok, err 0, glitches 0, effective ON/ON/OFF/ON, contact OK on all channels |
| storage | READY layout 2, write errors 0, dropped 0; surge storage READY |
| AMC3330 | DIAG high on all channels; surge total 0, board_wear OK |

Notes: only cab 2 has a Pi answering on port 9001 (remote link connects, time valid); the other four
have no valid time yet. Cabs 3–6 logged 1–2 surge `CM_SUSPECT` records (no wear). **PASS.**

## Soak 0.13.2 (bench board 02:56:7A:73:51:EF)
FOTA of the f49cabe image on 2026-12-12; soak from 18:52 with all relays ON, no load, AC 230 V, DIS_WDT
jumper removed. Read on 2026-12-13 13:20 / 17:20 and 2026-12-14 09:24 (uptime 138,810 s, 38.6 h).

| check | result |
|---|---|
| reset | none: `reset_count` 0, reset cause POWER_ON, no new event since seq 911 |
| watchdog | phase `run`, `lost` null, max gap 202 ms, no WATCHDOG event |
| heap_min | 11,280 B, unchanged from the start |
| relay | ok, err 0, glitches 0, effective ON on all channels |
| storage | READY, write errors 0, dropped 0; surge storage READY, checkpoint 40 |
| AMC3330 | DIAG high, glitch 0; surge total 0, mains_edge 0, meas_fault 0, board_wear OK |
| CT | 0 mA with no load; `energy_saved_mwh` unchanged for 38 h (no phantom energy) |

Notes: debug log dropped 192 lines (UART queue full, harmless), `i2c_recoveries` 1. Before the soak the owner
cut 24 V + battery with CH1 OFF: CH1 came back OFF from BKP9R (RELAY_RESTORE). **PASS.**

## Soak 0.14.0 (bench board 02:A2:C0:99:BD:88, CH3/CH4 fitted, mask 12)
Release image (git 708e6ab); soak from 2026-12-22 14:30 with CH3 OFF, CH4 ON, no load, AC 230 V, DIS_WDT
jumper and ST-LINK removed. Read on 2026-12-23 14:31 (uptime 86,766 s, 24.1 h). No PC logger: judged from
the board's own counters and event log.

| check | result |
|---|---|
| reset | none: uptime continuous, `reset_count` 0, no new event since seq 186 (before the soak) |
| watchdog | phase `run`, `lost` null, max gap 222 ms (same as at the start), no WATCHDOG event |
| heap_min | 11,280 B, unchanged from the start (no Pi connected) |
| relay | ok, err 0, glitches 0, CH3 stayed OFF, CH4 stayed ON; mask 12 kept, CH1/CH2 `DISABLED` |
| storage | READY, write errors 0, dropped 0; surge storage READY |
| AMC3330 | DIAG high, glitch 0; surge total 0, board_wear OK |
| CT | 0 mA with no load; energy unchanged (1,096 mWh) |

Notes: debug log dropped 114 lines, `dma_xfer_err` 9 (debug UART only). **PASS.** Not covered: relay
switching during the soak, a Pi connected, a real load, and all four channels enabled as in the cabinets.
