# Supervisor task

**สถานะ implement:** `docs/phase4-power.md` (heartbeat registry, safe mode, ล้างตัวนับหลัง 10 นาที; ยังไม่มี HardFault capture)

## หน้าที่
ตัดสินว่าระบบยังทำงานดีพอที่จะ toggle watchdog หรือไม่ เก็บเหตุผลของการ reset
ตรวจ boot loop และดูแล time module (RTC)

## Owns
| Resource | หมายเหตุ |
|---|---|
| PE7 Clr_wdt (หลัง boot phase) | STWD100 (WDT801) ต้อง toggle ภายใน 1.12 s, ปิดได้ด้วย jumper DIS_WDT801 เท่านั้น |
| health registry (heartbeat ของแต่ละ task) | — |
| reset cause (จาก Init), จำนวน reset, ข้อมูล crash | BKP slot ของ Supervisor ดู [bkp-rtc](../drivers/bkp-rtc.md) |
| RTC + magic ของ RTC (Time module) | UTC ภายใน, ระบุว่าเวลา valid หรือไม่, ห้าม reset backup domain |

## กฎ
- **WDT 2 ช่วง (S4-1):** boot phase เป็นของ [Init](init.md) Supervisor รับต่อเมื่อ task ที่จำเป็นส่ง heartbeat แรกครบ
- toggle เฉพาะเมื่อ task ที่จำเป็นในสถานะปัจจุบันส่ง heartbeat ภายในกรอบเวลาของตัวเอง
  (เช่น Network ไม่จำเป็นใน BACKUP/LOW_POWER/safe mode)
- ไม่มี task อื่นได้ toggle PE7
- priority ต่ำกว่า Control/Acquisition/Power โดยตั้งใจ ถ้า task ข้างบนกิน CPU จนตัวเองไม่ได้รัน ก็ควร reset
- **Safe mode (S6-5):** reset ≥ 5 ครั้งใน 10 นาที → boot ครั้งถัดไปเข้า safe mode (ให้ Init อ่านค่านี้)
  ใช้เวลา RTC ถ้า valid ถ้าไม่ valid ใช้จำนวน reset ติดกันแทน
- HardFault handler บันทึก PC/LR/สาเหตุลง BKP ก่อน reset (ถ้าทำได้อย่างปลอดภัย)
- ตรวจ stack high-water, heap ต่ำสุด, คิวเต็ม/drop และรายงานเป็น diagnostic

## Input
heartbeat (progress counter ต่อ task), fault report จาก task ต่างๆ

## Output
สถานะสุขภาพระบบ (snapshot), event ไปที่ Storage

## การทดสอบ (gate ของ Phase 1 และ 4)
- ถอด jumper DIS_WDT: boot ปกติ, ไม่เสียบ LAN, จำลอง task ค้าง → WDT reset จริง และหลัง reset PCA ยังคงสถานะเดิม (I1)
- จำลอง boot loop ให้ถึงเกณฑ์ → เข้า safe mode

## Bug: watchdog reset ปลอม (แก้ใน 0.12.4, 2026-12-08)

อาการ: บอร์ด .223 (0.12.3, ถอด jumper DIS_WDT) reset เองด้วยสาเหตุ `PIN` 5 ครั้งใน 17 ชม. (ห่างกัน 22 นาที ถึง 10 ชม.)
ใน soak 24 ชม. ก่อนหน้า (jumper ยังเสียบ) serial log มี `SUP: stopped kicking watchdog (heartbeat_lost: control)`
ที่นาทีที่ 32 แต่ status ตอนนั้นและหลังจากนั้นแสดง heartbeat ของ control อายุไม่กี่ ms ตลอด: control ไม่ได้ค้างจริง

สาเหตุ: loop ของ Supervisor อ่าน `now = xTaskGetTickCount()` ก่อน แล้วค่อยเทียบ `now - lastBeat[t]` ทีละ task
Supervisor มี priority ต่ำ (BelowNormal) ถ้า tick ขึ้นระหว่างสองจังหวะนี้และ task ที่ priority สูงกว่า (control ตื่นทุก 20 ms)
แทรกเข้ามาส่ง heartbeat `lastBeat` จะใหม่กว่า `now` ผลลบแบบ unsigned กลายเป็น ~4 พันล้าน → ถือว่า task หาย
→ หยุดเตะ STWD100 → reset 1.12 s ต่อมา เกิดได้น้อย (ต้องให้ Supervisor ถูกเลื่อนไปชนขอบ tick พอดี) จึงเว้นหลายชั่วโมง
และไม่เห็นตอนเสียบ jumper เพราะบอร์ดไม่ reset (แค่ phase ค้างเป็น `heartbeat_lost`)

แก้: อ่าน `lastBeat[t]` ก่อนแล้วค่อยอ่าน tick (tick ไม่ถอยหลัง ผลต่างจึงไม่ติดลบ) ทั้งใน loop และ
`Supervisor_HeartbeatAgeMs` เพิ่มบันทึกเหตุที่ปล่อย watchdog ใน BKP10R/BKP11R (ดู [bkp-rtc](../drivers/bkp-rtc.md))
boot ครั้งถัดไปบันทึก event `ST_EV_WATCHDOG` (16: task, อายุ heartbeat, uptime) พิมพ์ทาง serial และแสดงใน
`/api/status` → `sys.watchdog.prev_stop` จนถึง reset ครั้งต่อไป

บทเรียนสำหรับ soak: ต้องถอด jumper DIS_WDT และตรวจ `sys.watchdog.phase` = `run` ตลอด
(ค้นใน serial log ด้วยคำ `stopped kicking` อย่ากรองคำว่า `heartbeat` ทิ้ง)

ผลทดสอบ (บอร์ด .223, ถอด jumper DIS_WDT ทั้งสองรอบ):

| firmware | ช่วงเวลา | reset |
|---|---|---|
| 0.12.3 | 2026-12-07 15:16 → 12-08 07:33 (~17 ชม.) | 5 ครั้ง (PIN) ห่างกัน 22 นาที – 10 ชม. |
| 0.12.4 | 2026-12-08 09:23 → 12-09 10:14 (24.85 ชม.) | **0** phase `run` ตลอด (poll ทุก 2 s), watchdog max gap 203 ms, event log ไม่มี BOOT ใหม่, heap_min 4,952 B คงที่ |

ยังไม่ได้ทดสอบ: reset จริงจาก watchdog บน 0.12.4 เพื่อดูว่า `ST_EV_WATCHDOG` / `prev_stop` ถูกบันทึก
(serial `WDTTEST` ทำให้ reset 1 ครั้ง รีเลย์ไม่เปลี่ยน ต้องรอให้บอร์ดนิ่ง 10 นาทีก่อนเพื่อไม่ให้ใกล้ safe mode)
