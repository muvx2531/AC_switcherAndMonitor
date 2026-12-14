# Surge detection: design (อนุมัติ D1–D8 แล้ว, D8 2026-12-06)

สถานะ: **design อนุมัติแล้ว** (2026-12-05) · ยังไม่มี code · เริ่มที่ phase S1
อ้างอิง: `F:\SmartSwitch\SURGE_DETECTION_SPEC.md` (spec ต้นแบบ ใช้เป็นไอเดีย ไม่ใช่ข้อกำหนด),
`SitePower.pdf` (schematic 22/10/2026), [phase3-acquisition.md](phase3-acquisition.md),
[ac-quality.md](ac-quality.md), [phase5a-storage.md](phase5a-storage.md),
[remote-link-protocol.md](remote-link-protocol.md)

สิ่งที่ feature นี้ทำ: **นับและจัดระดับ surge** ต่อ line เพื่อบอกว่า site ไหนโดนบ่อย และ MOV ตัวไหนควรตรวจก่อน
แยก surge จากภายนอกออกจาก transient ที่เกิดจากรีเลย์ของเราเอง
Firmware **ไม่ได้ป้องกัน** surge ตัวป้องกันจริงคือ MOV TMOV20RP275E

---

## 1. Hardware จริงที่ต้องออกแบบตาม (ต่างจาก spec ต้นแบบ)

| เรื่อง | spec ต้นแบบ | บอร์ดจริง (schematic + firmware) |
|---|---|---|
| จำนวน line | 3 | **4** (AMC3330 ×4, DIAG_S1..4 = PD8/PD10/PD12/PD14) |
| PB0 / PB1 | 4–20 mA | **vSense_P4 / vSense_N4** (line 4) |
| PCA9536 IO3 | backup-power relay | **รีเลย์ CH4** |
| Divider | 4 × 499k + 4.99k | ✔ ตรง schematic (BOM: R202/R203/R206/R207 499k, RSNS 4.99k 0.1%) → 1 : 401 → **V = (P − N) × 200.5** |
| | | ⚠️ `SmartSwitch_DesignDoc/02_Hardware_Blocks/05_AC_Voltage_AMC3330.md` ยังเขียน 6 × 499k + 7.5k (×200.1) ซึ่งเป็นค่าเก่า firmware ใช้ 200.1 อยู่ ต่างกัน 0.2 % (calibration รายช่องจะกลบส่วนนี้) |
| Relay NC, IO high = OFF | ✔ | ✔ (latch 0 = ON) |
| MOV | ไม่ระบุตำแหน่ง | **R120 ที่ขาเข้า** (VAC–N, ก่อนรีเลย์) + **R102 / R107 / R113 / R119 ที่ output** แต่ละช่อง (VAClineX–N) |
| CT | ไม่พูดถึง | PA6 (ADC1/2 IN6) อยู่ใน acquisition เดียวกัน ต้องคงไว้ |
| VBAT | ไม่พูดถึง | PC3 (IN13) อยู่ใน acquisition เดียวกัน |

### 1.1 ช่วงที่วัดได้
- AMC3330 linear ±1 V → **±401 V** ที่สาย, clip ±1.25 V → **±501 V**
- ค่าระหว่าง 401–501 V อยู่นอก linear range ของ datasheet จึงเป็นค่า**โดยประมาณ**
- ไฟปกติ 230 V → peak 325 V · 253 V (+10 %) → peak 358 V
- TMOV20RP275E varistor voltage 430 V ±10 % (387–473 V) → MOV เริ่มนำไฟแถว ๆ 400 V

### 1.2 Filter ด้าน input ของ AMC3330 (สำคัญ)
R205/R206 10 Ω + C209 1 nF C0G คร่อม INP–INN, source impedance = RSNS 4.99k (ขนานกับ 2 MΩ)
→ **τ ≈ 5.0 µs, fc ≈ 32 kHz**
- spike สั้นกว่า ~5 µs จะถูกลดขนาดลง ส่วน surge 1.2/50 µs ผ่านได้เกือบเต็ม (peak ลดลงไม่กี่ %)
- เลยไม่จำเป็นต้อง sample ทุก ≤ 3 µs ตาม spec (FR-2) **sample ช่องละ ~8 µs ก็พอ**
- เกณฑ์ "saturate < 5 µs vs ≥ 5 µs" (Level 3/4 ของ spec) อยู่ในสเกลเดียวกับ τ จึงใช้ไม่ได้ (ดูข้อ 4)

### 1.3 Surge จริงจะ clip เกือบทุกครั้ง
เมื่อเกิด surge จริง (ฟ้าผ่า/ไฟกระชาก) MOV จะ clamp ไว้ที่ประมาณ 500–700 V ซึ่งเกิน 501 V
ดังนั้น surge จริงเกือบทุกครั้งจะเห็นเป็น **clip** ตัวที่แยกความแรงได้คือ **ระยะเวลา**ที่เกิน threshold/clip
ส่วน Level ที่ peak 400–500 V ส่วนใหญ่จะมาจาก transient เล็ก ๆ (switching, spike ในสาย)

### 1.4 มองเห็นอะไรได้บ้าง (โครงสร้าง NC + AMC หลังรีเลย์)
- line ที่ **ON** (NC ปิด) ต่อกับ VAC ร่วมกันทุกช่อง → surge จาก**ฝั่งไฟเข้า**จะเห็นพร้อมกันทุก line ที่ ON
- surge จาก**ฝั่งสายโหลด** (สายยาวไปยังอุปกรณ์) จะเห็นแรงที่ line นั้น line เดียว
- line ที่ **OFF** ยังวัด VAClineX–N ของสายโหลดอยู่ → เห็น surge ฝั่งโหลด แต่ไม่เห็นฝั่งไฟเข้า
  (spec บอกว่า line ที่ OFF วัดไม่ได้ ซึ่งถูกเพียงครึ่งเดียว)
- ถ้าทุก line OFF → มองไม่เห็น surge ฝั่งไฟเข้าเลย (บันทึกเป็นช่วง "blind")
- มองไม่เห็น L–PE / N–PE (AMC วัด L–N เท่านั้น) และไม่มี MOV ไป PE เลย (PE_chassi ที่ P104 ไม่ได้ต่อกับอะไร) → common mode ดูข้อ 5.2
- บอร์ดที่ไม่มี AMC3330 (`amc_fitted = 0`, เช่น board 1) หรือ rail +3.3V_AMC ปิด (ใช้แบต) → feature ปิด

---

## 2. ADC acquisition ใหม่ (ส่วนที่กระทบ firmware เดิมมากที่สุด)

ตอนนี้: ADC1+ADC2 dual regular simultaneous, TIM3 6.4 kHz (= 128 × f, sync ความถี่), 5 ranks,
sampling 480 cycles → ใช้กับ RMS, PQ, THD, P/PF, energy, waveform

### 2.1 ข้อเสนอ: fast stream + decimate ×20
| ค่า | เดิม | ใหม่ |
|---|---|---|
| Trigger | TIM3 TRGO 128·f (6.4 kHz) | **TIM8 TRGO 128·f·20 ≈ 128 kHz** (TIM8 clock 168 MHz → ARR ≈ 1312, step 0.04 Hz = sync คลาดไม่เกิน ±0.02 Hz; เดิม ±0.002 Hz; TIM8 ยังว่าง) |
| Ranks ต่อ ADC | 5 (P1–4/N1–4, CT/VBAT) | 5 เหมือนเดิม: ADC1 = P1..P4, CT · ADC2 = N1..N4, VBAT |
| Sampling time | 480 cycles | **15 cycles** (27 cycles/conv @ 21 MHz = 1.29 µs → 5 ranks = 6.4 µs < 7.1 µs ที่ 55 Hz) |
| ระยะ sample ต่อ line | 156 µs | **7.8 µs** |
| P กับ N | sample พร้อมกัน | sample พร้อมกัน (dual mode) → ค่าผลต่างแม่น ไม่มี skew |
| DMA | DMA2 Stream0, half = 64 samples | DMA2 Stream0 เหมือนเดิม, buffer ≈ 2 × 80 sequences × 5 words ≈ **6.4 KB** SRAM, interrupt ~1.6 kHz |

ใน DMA ISR ทำ 2 อย่างกับทุก sample:
1. **Decimate**: เฉลี่ย 20 sample → 1 sample ที่ 6.4 kHz = 128 × f เท่าเดิม
   แล้วส่งเข้า buffer เดิมของ `acq` task → `power_quality.c`, RMS, waveform, history **ไม่ต้องแก้**
   (การเฉลี่ย 20 จุดยังช่วยลด noise และเป็น anti-alias filter ไปในตัว)
2. **Surge detector**: คำนวณ D = P − N ของแต่ละ line แล้วเทียบกับ threshold และ clip พร้อมเก็บ min/max
   ใช้ประมาณ 40 cycles ต่อ sequence → **~3 % CPU**

### 2.2 ทำไมไม่ใช้ Analog Watchdog (ADC AWD) ตาม FR-3
- AWD ของ F407 มี window เดียวต่อ ADC ถ้าตั้งให้ดู "ทุก channel" ก็จะดู CT/VBAT (rank 5) ด้วยจนเกิด false trigger
  ถ้าตั้งให้ดูช่องเดียวก็ดูได้แค่ line เดียว
- AWD ดูทีละขา (single-ended) แต่ common mode ของ AMC แต่ละตัวต่างกัน (1.434–1.461 V) ทำให้ threshold คลาด ±6 V
- ยังไงเราก็ต้องแตะทุก sample เพื่อ decimate อยู่แล้ว การเทียบเพิ่มอีก 2 ครั้งจึงแทบไม่มีต้นทุน
  แถมได้ผลต่าง P − N ที่ถูกต้องจริง
→ เลือกใช้ **software detection ใน DMA ISR**

### 2.3 ความเสี่ยงที่ต้องพิสูจน์บน bench
- sampling 15 cycles: ขา ADC ต่อกับ OUTP/OUTN ของ AMC ตรง ๆ (ไม่มี C ภายนอก) ต้องเทียบ RMS/THD กับ fw 0.9.x
  ว่าต่างไม่เกิน ±0.2 V และ THD ±0.1 % ถ้าไม่ผ่าน ให้ขยับเป็น 28 cycles แล้วลด decimation เป็น ×16
- เปลี่ยน TIM3 เป็น TIM8: ต้องตรวจโค้ด sync ARR และค่าชดเชย phase ของ CT (rank delay ใหม่ 1.29 µs/rank แทน 23.4 µs)
- งานใน ISR ต้องจบเร็ว เพื่อไม่ให้ ADC overrun ระหว่างที่ flash/Ethernet ทำงานหนัก (ทดสอบตอน FOTA upload)

---

## 3. การตรวจจับ surge

ทำงานต่อ line บน D = (P − N) × scale (calibrated)

| ค่า | Default | หมายเหตุ |
|---|---|---|
| Threshold | **400 V** | ตาม spec, ใกล้จุดที่ MOV เริ่มนำ |
| Clip level | 495 V | ใต้ 501 V เล็กน้อย |
| Event hold-off | 10 ms | ระหว่างนั้นยังเก็บ peak และเวลาอยู่ |
| ปลาย event | ลงมาต่ำกว่า threshold ต่อเนื่อง 10 ms | |

บันทึกต่อ event (ค่าดิบ เพื่อให้คำนวณ Level ใหม่ทีหลังได้):
- `lines_mask`: line ที่เกิน threshold ภายใน **±1 sample (8 µs)** ของ line แรก
- polarity, peak (V), **t_over** = เวลาที่ |D| ≥ threshold (µs, ละเอียด 7.8 µs), **t_clip** = เวลาที่ clip (µs)
- relay state ทั้ง 4 ช่อง ณ ตอนนั้น

### 3.1 Guard กัน false trigger (spec ไม่มี แต่บอร์ดเราต้องมี)
- **AMC fail-safe**: เมื่อ high side ของ AMC ไม่พร้อม (DIAG low) output จะลงไป −2.5 V ซึ่งดูเหมือน **−500 V clip** →
  ไม่นับเป็น event เมื่อ DIAG low หรือเมื่อค่า clip ลบค้างนานกว่า 2 ms (surge จริงสั้นกว่านั้นมาก)
- ตอนเปิด rail +3.3V_AMC หรือ AMC เพิ่ง start → พัก detector 500 ms
- rail ปิด / `amc_fitted = 0` / `RAIL_OFF` → detector ปิด

---

## 4. การจัดระดับ (Level) ปรับให้เข้ากับ hardware

เกณฑ์ใน spec (saturate < 5 µs vs ≥ 5 µs) วัดไม่ได้จริง เพราะ filter τ 5 µs และ sample ทุก 7.8 µs
ข้อเสนอคือใช้ **เวลาที่อยู่เหนือ threshold** (t_over) แทน ซึ่งสัมพันธ์กับพลังงานที่ MOV รับไปมากกว่า

| Level | เงื่อนไข (default, config ได้) | ความหมาย |
|---|---|---|
| 1 | peak 400–450 V, ไม่ clip | เบา |
| 2 | peak 450 V–clip, ไม่ clip | ปานกลาง |
| 3 | clip, t_over < **50 µs** | แรง |
| 4 | clip, t_over ≥ 50 µs | รุนแรง (ประเภทที่ทำให้ MOV เสื่อม) |

ค่า 50 µs เป็นค่าตั้งต้น ต้องปรับจากข้อมูลจริงในสนาม
เนื่องจากเก็บค่าดิบ (peak, t_over, t_clip) ไว้ทุก event จึงคำนวณ Level ย้อนหลังใหม่ได้

---

## 5. การแยกประเภท

| Type | เงื่อนไข |
|---|---|
| `switching` | เริ่มภายใน **50 ms** หลัง Control เขียน PCA9536 สำเร็จ (ใช้กับทุก line ตาม FR-10) |
| `surge` | นอกเหนือจากนั้น |
| `cm_suspect` | หลักฐานทางอ้อมว่าเป็น common mode (ข้อ 5.2) ไม่นับเข้า MOV stress |

เพิ่ม**ที่มา** (origin) จากข้อ 1.4 ซึ่ง spec ไม่มี:
| Origin | เงื่อนไข | MOV ที่รับภาระ |
|---|---|---|
| `incoming` | เห็นบนทุก line ที่ ON พร้อมกัน (≥ 2 line หรือ line เดียวที่ ON อยู่) | R120 (ขาเข้า) + output ที่ ON |
| `load_side` | เห็นแค่ line เดียว ทั้งที่ line อื่นที่ ON ไม่เห็น หรือเกิดบน line ที่ OFF | output MOV ของ line นั้น |
| `unknown` | มีแค่ line เดียวที่วัดได้ | — |

Hook: `control.c` บรรทัดที่เรียก `PCA9536_WriteMasked` → แจ้ง Acquisition ทันทีหลังเขียนสำเร็จ
(ส่งเวลา DWT cycle counter + mask ของช่องที่เปลี่ยน) ครอบทุกทาง: web, OLED/ปุ่ม, remote, power-cycle, rule (c)

**MOV stress counter**: นับ `surge` Level 3–4 ต่อ MOV (R120, R102, R107, R113, R119) ตาม origin
เพื่อตอบคำถามว่า "MOV ตัวไหนควรตรวจก่อน" ได้ตรง ๆ

---

## 6. เวลาตอบสนองของรีเลย์: ตัดออก (D4, 2026-12-05)

ไม่อยู่ใน feature นี้ ให้ใช้ contact check เดิมใน `power_quality.c` (`OK / NO_VOLTAGE / STUCK_ON`) อย่างเดียว
เหตุผล: รีเลย์ของเราสลับน้อยมาก (มีแค่ power-cycle เป็นครั้งคราว) จึงไม่น่าสึกภายในอายุใช้งาน
ค่าเวลาที่วัดได้ยังถูกเวลา arc กลบจนดูแนวโน้มไม่ออก และ contact check เดิมก็จับกรณีที่ "สั่งแล้วไม่ตัดจริง" ได้อยู่แล้ว
(hook ของ Control ในข้อ 5 ยังจำเป็นสำหรับ switching window)

### 5.1 แจ้งเตือนให้เปลี่ยนบอร์ด (อนุมัติ 2026-12-05)
MOV บัดกรีติดบอร์ด ดังนั้น MOV stress = อายุของบอร์ด

| สถานะ `board_wear` | เงื่อนไข (ต่อ MOV ตัวใดตัวหนึ่ง, config ได้) | ผล |
|---|---|---|
| `OK` | ต่ำกว่า WARN | — |
| `WARN` | wear index ≥ **50 %** (D8) | หน้าเว็บแถบเหลือง, event `SURGE_WEAR` |
| `REPLACE_BOARD` | wear index ≥ **100 %** (D8) | หน้าเว็บแถบแดง, OLED, event `SURGE_WEAR`, remote status + event |

- นับเฉพาะ `surge` (ไม่นับ `switching`) แยกต่อ MOV ตาม origin (ข้อ 5)
- (เดิม: Level 4 ≥ 20 หรือ Level 3 ≥ 100 ถูกแทนด้วย wear index ตาม D8 ข้างล่าง ยังแสดงจำนวน L3/L4 บนเว็บเหมือนเดิม)
- **ค่าเกณฑ์ทั้งหมดเป็นค่าสมมติตั้งต้น** เพราะบอร์ดวัดกระแสผ่าน MOV ไม่ได้ (เห็นแค่แรงดันที่ clip 501 V)
  แต่ datasheet ใช้กระแสเป็นเกณฑ์ จึงต้องปรับจากข้อมูลจริงในสนาม
- สถานะเป็น latch: ลดลงไม่ได้ยกเว้น `CLRSURGE` ทาง serial (D5 แก้) ถ้าแก้ limit สถานะจะถูกคำนวณใหม่จาก counter
- แค่แจ้งเตือน **ไม่ไปยุ่งกับรีเลย์**
- ข้อจำกัด: TMOV20RP275E มี thermal fuse ในตัว ถ้า fuse ขาด MOV จะหลุดออกจากวงจรโดยไม่มีสัญญาณ
  บอร์ดตรวจไม่ได้ (ต้องแก้ hardware ถ้าอยากรู้ ถือเป็นเรื่องของบอร์ด rev ถัดไป)


#### Wear index ถ่วงน้ำหนักด้วย t_clip (D8, อนุมัติ 2026-12-06)

MOV สึกตาม**กระแสต่อพัลส์ × จำนวนพัลส์** (กราฟ pulse rating ใน datasheet: พัลส์เล็กทนได้มากครั้ง,
พัลส์ใหญ่ทนได้น้อยครั้ง) บอร์ดวัดกระแสไม่ได้ จึงใช้ **t_clip** (เวลาที่อยู่เหนือ ~495 V ซึ่งเป็นช่วงที่ MOV นำกระแส)
เป็นตัวแทนขนาดพัลส์ แล้วสมมติกรณีแย่สุดของแต่ละช่วง:

| ช่วง | เงื่อนไข | กระแสที่สมมติ (8/20) | จำนวนพัลส์ที่ทนได้ N | น้ำหนักต่อ event = 1/N |
|---|---|---|---|---|
| W0 | ไม่ clip (t_over เท่านั้น) | MOV แทบไม่นำ | — | 0 |
| W1 | t_clip < 20 µs | ≤ 100 A | ค่าจาก datasheet | 1/N1 |
| W2 | 20–50 µs | ≤ 1 kA | ค่าจาก datasheet | 1/N2 |
| W3 | 50–200 µs | ≤ 5 kA | ค่าจาก datasheet | 1/N3 |
| W4 | > 200 µs | ~ I_max | 1 | 1 |

- **wear index ต่อ MOV** = Σ น้ำหนักของ `surge` event ที่ MOV นั้นรับ (ตาม origin ข้อ 5) × 100 %
- ขอบช่วง t_clip และค่า N ทั้งหมดเป็น **placeholder**: N อ่านจากกราฟ pulse rating ของ TMOV20RP275E
  ส่วนความสัมพันธ์ t_clip → กระแส ต้อง **calibrate ด้วย surge generator ใน S4** (ฉีด combination wave ที่รู้ค่า)
- ความแม่นระดับ **order of magnitude** ใช้เป็นสัญญาณเตือนแบบระมัดระวัง (ตั้งใจให้เตือนก่อนของจริง) ไม่ใช่ % อายุที่แท้จริง
- `cm_suspect` และ `switching` ไม่ถูกนับ · เก็บ t_over/t_clip ดิบทุก event อยู่แล้ว ถ้าตารางเปลี่ยน
  wear index คำนวณใหม่ย้อนหลังได้ (สถานะยัง latch ตาม D5)
- ข้อจำกัดของรุ่น 1 (สรุป): วัดแรงดันได้ถึง ~500 V, กระแส MOV วัดไม่ได้, กระแสรั่วของ MOV ที่เสื่อม (µA → mA)
  ต่ำกว่า noise ของ CT (~13 mA), thermal fuse ขาดตรวจไม่ได้, CM ได้แค่ `cm_suspect`

### 5.2 Common mode: `cm_suspect` (D7, อนุมัติ 2026-12-05)

ฟ้าผ่ามักเป็น **common mode (CM)**: L และ N ขึ้นพร้อมกันเทียบ PE ส่วน AMC3330 วัด L−N จึงแทบไม่เห็น
และ MOV ทั้ง 5 ตัวคร่อม L–N จึงไม่รับ CM ด้วย แรงไปตกที่ฉนวนระหว่างฝั่ง AC กับฝั่ง 24 V แทน
(barrier ของ AMC3330, รีเลย์ coil–contact 5 kV, creepage บน PCB, PSU 24 V)

ผลต่อการออกแบบ:
- **MOV stress / `board_wear` ยังถูก**: CM ไม่ผ่าน MOV ของเรา จึงนับเฉพาะ DM ตามเดิม
- CM จริงไม่ล้วน: L/N impedance ไม่เท่ากันทำให้มี DM ส่วนหนึ่ง (mode conversion) → เห็นเป็น surge Level ต่ำ ทั้งที่เหตุการณ์จริงใหญ่กว่า
- CM ที่ชันเกิน CMTI ของ AMC3330 อาจทำให้ output กระโดดเป็นค่าขยะ → อาจถูกนับเป็น DM ปลอม

firmware วัด CM ตรง ๆ ไม่ได้ จึงเพิ่ม event type **`cm_suspect`** จากหลักฐานทางอ้อม
(**ไม่นับเข้า MOV stress / `board_wear`**, เกณฑ์ทั้งหมดเป็นค่าเริ่มต้นที่ต้องจูนใน S4):

| หลักฐาน | เหตุผล |
|---|---|
| spike เกิด **พร้อมกันทั้งบน line ที่ ON และ line ที่ OFF** | DM จากไฟเข้าไปไม่ถึง line ที่ OFF (รีเลย์เปิด) ส่วน DM ฝั่งโหลดเกิดทีละ line ถ้าเห็นทั้งสองแบบพร้อมกันจึงน่าจะเป็น CM coupling หรือ AMC ถูกรบกวน |
| **CT spike** (fast stream, rail หรือ step ใหญ่) โดยไม่มี spike แรงดันที่สอดคล้องกัน | กระแส CM ไหลลงดินผ่าน Y-cap ใน PSU ของโหลด CT ที่คล้องสาย L เส้นเดียวจะเห็น ต้องวัดก่อนว่าวงจร CT ตอบสนองพัลส์ระดับ µs ได้แค่ไหน |
| **DIAG_Sx** ของ AMC กระพริบ หรือ fail-safe output | AMC ถูกรบกวนเกิน CMTI |
| อาการข้างเคียงในหน้าต่างเดียวกัน: I2C recovery, ETH link/PHY error | หลักฐานประกอบเท่านั้น ใช้ตัดสินเดี่ยว ๆ ไม่ได้ |

event ที่เข้าข้อ 1 หรือข้อ 3 จะถูกบันทึกเป็น `cm_suspect` **แทน** `surge` (กัน DM ปลอมไปเพิ่ม MOV stress)
เก็บ peak/t_over ดิบไว้เหมือน event อื่น เพื่อจัดประเภทใหม่ย้อนหลังได้ถ้าเกณฑ์เปลี่ยน

**ฮาร์ดแวร์รุ่นถัดไป (บันทึกไว้, ไม่ใช่งาน firmware):** เพิ่ม AMC3330 ตัวที่ 5 วัด **N–PE**
(divider แบบเดียวกัน) เพื่อวัดขนาด CM ได้ตรง ๆ ควรพิจารณาเพิ่มอุปกรณ์ป้องกัน L–PE / N–PE
(MOV + GDT แบบ "3+1") และปิด open item A6 (EGND → PE) ด้วย ดู
`SmartSwitch_DesignDoc/05_Verification/01_Open_Items.md` · ระดับตู้: การป้องกัน CM หลักคือ SPD Type 2
(L–PE, N–PE) ในตู้ ต้องระบุในคู่มือติดตั้ง

---

## 7. Storage

| ข้อมูล | ที่เก็บ |
|---|---|
| Event ราย surge | **event log เดิม** (chip 1, 0x020000, 32 B, seq + RTC + uptime + CRC) เพิ่ม `ST_EV_SURGE`: a = line mask \| polarity \| level \| type \| origin, b = peak V×10, c = t_over µs (16 บิตบน) \| t_clip µs (16 บิตล่าง) — record จริงเก็บแค่ a, b, c (`EventRec` ทิ้ง d) |
| Counters สะสม (line × level × type + MOV stress) | **partition ใหม่** บน chip 1 ช่วงว่าง (เช่น 0x520000, 64 KiB) เป็น checkpoint ring (record ~256 B มี `last_event_seq`) |
| ตอนบูต | อ่าน checkpoint ล่าสุด แล้วนับ `ST_EV_SURGE` ที่ seq > `last_event_seq` จาก event log เพิ่ม → counter ไม่หายแม้ไฟดับระหว่างเขียน |

กันพายุ surge (ฟ้าผ่าต่อเนื่อง) ไม่ให้ flash สึกหรือ event log ถูกกลบ:
- บันทึก event แยกตัวได้ไม่เกิน **20 รายการ/นาที/line** ส่วนที่เกินจะเป็น record สรุป "ถูกยุบ N ครั้ง" แต่ counter ยังนับครบทุกครั้ง
- เขียน checkpoint เมื่อมีการเปลี่ยนแปลงเท่านั้น อย่างมาก 1 ครั้ง/นาที

**Reset ได้ทาง serial USART6 เท่านั้น** (D5 แก้ 2026-12-12, fw 0.13.2): MOV บัดกรีติดบอร์ด ถ้าถึงเกณฑ์ต้องเปลี่ยนก็คือ**เปลี่ยนทั้งบอร์ด**
แต่บนโต๊ะทดสอบการสับเบรกเกอร์ทำให้ wear ปลอมสะสม (บอร์ด 02:56:7A:73:51:EF ขึ้น 525 %, 02:61:48:2C:B5:9B ขึ้น 3216 %) จึงต้องล้างได้
- คำสั่ง `CLRSURGE,<MAC 4 ตัวท้าย>` ทาง USART6 (ต้องต่อสายที่บอร์ด) ไม่มีทางเว็บหรือ remote
- ล้าง counter ทุกตัว, wear ของ MOV ทั้ง 5 ตัว, `board_wear` = OK; **เก็บ** เลข seq และประวัติ event ไว้; `clears` +1
- บันทึก event `SURGE_CLEAR` (18) พร้อม wear / จำนวน surge ก่อนล้าง และเขียน checkpoint ทันที (last_seq = seq ปัจจุบัน
  บูตครั้งถัดไปจึงไม่นับ event เก่าซ้ำ)
- tester ล้างเป็นขั้นสุดท้ายของการทดสอบในโรงงาน
- `STFORMAT` และ FOTA ต้อง**ไม่ลบ** partition ของ surge (มี superblock ของตัวเอง, `STFORMAT` ข้ามไป)
- counter checkpoint เขียนแบบ 2 สำเนา (A/B เหมือน config) กันข้อมูลเสียจาก flash
- event surge ใน event log ทั่วไปอาจถูก ring ทับเมื่อผ่านไปหลายปี แต่ counter ไม่หาย และ RPi ได้สำเนาทุก event ผ่าน remote link (D6)
- switching event ที่เกิดตอน production test ไม่นับเป็นภาระของ MOV อยู่แล้ว

เวลาที่บันทึกใช้ RTC ซึ่ง RPi ตั้งด้วยคำสั่ง `time` ถ้ายังไม่เคยได้เวลา (`rtc_s = 0`) ใช้ uptime แทน ซึ่งตอบคำถามข้อ 1 ของ spec

---

### 7.1 ตำแหน่งบน flash: chip 2 (อนุมัติ 2026-12-05)
ย้ายข้อมูล surge ทั้งหมดไปไว้บน **chip 2** แทนที่ chip 1 / event log ทั่วไป เพื่อไม่ให้ `STFORMAT` (ลบ chip 1) ไปลบ
และไม่ให้พายุ surge ดัน event อื่นออกจาก log

| Address (chip 2) | Size | เก็บอะไร |
|---|---|---|
| 0x000000–0x201FFF | 2 MiB + 8 KiB | FOTA staging / backup / boot record A/B (เดิม) |
| 0x202000 | 1016 KiB | ว่าง เผื่อ FOTA โตขึ้น |
| 0x300000 | 4 KiB | surge superblock |
| 0x301000 | 64 KiB | surge counters A/B + board_wear (record 256 B, ≤ 1/นาที) |
| 0x320000 | 1 MiB | surge event ring (32 B, ~32,000 รายการ) |
| 0x420000 | ~11.9 MiB | ว่าง |

ผลต่อแผน: ตารางในข้อ 7 ที่บอกว่าใช้ "event log เดิม / partition บน chip 1" ให้ถือตามข้อนี้แทน
ตอนบูตจะนับต่อจาก surge ring ของตัวเอง ต้องตรวจว่า bootloader (รวม rescue mode) ไม่เขียน chip 2 นอกช่วง 0x000000–0x201FFF
และต้องทดสอบตอน FOTA upload พร้อมกับมี surge event (SPI bus เดียวกัน คนละ CS)

### 7.2 Chip 1 layout v2 (อนุมัติ 2026-12-05, ทำใน S3)
| Address (chip 1) | layout 1 (fw ≤ 0.9.x) | layout 2 |
|---|---|---|
| 0x000000–0x002FFF | config A/B, superblock | เหมือนเดิม (superblock version 2) |
| 0x010000 | energy 64 KiB | เหมือนเดิม |
| 0x020000 | event log 1 MiB | ว่าง (สำรอง) หลัง migrate |
| 0x120000 | PQ history รายนาที 4 MiB (~91 วัน) | เหมือนเดิม |
| 0x520000 | ว่าง | **event log 4 MiB** (131,072 รายการ) |
| 0x920000 | ว่าง | **PQ history รายชั่วโมง 2 MiB** (~7.5 ปี, เขียนตั้งแต่ 0.12.3) |
| 0xB20000–0xFFEFFF | ว่าง | ว่าง ~4.9 MiB |

Migration อัตโนมัติตอนบูตครั้งแรกด้วย fw ใหม่: superblock = layout 1 → คัดลอก event เดิมไป 0x520000 → ตรวจ CRC →
เขียน superblock layout 2 เป็นขั้นตอนสุดท้าย (ถ้าไฟดับก่อนหน้านั้น ข้อมูลเดิมยังอยู่ บูตครั้งต่อไปเริ่มคัดลอกใหม่)
บอร์ด 30 ตัวของ lot (fw 0.9.0) ยังอยู่บน bench ทั้งหมด (ยืนยัน 2026-12-05) จึงทดสอบ migration และตัดไฟระหว่าง migrate ในโรงงานได้ก่อน
หลังอัปเดต tester app ต้องตรวจ: storage `READY`, layout 2, `event_seq` ไม่ลดลง, surge partition พร้อมใช้ (`STFORMAT` เพื่อให้บอร์ดออกจากโรงงานแบบสะอาดได้ ไม่ลบข้อมูล surge)
Migration ต้องทำใน storage task **หลังบูต** (state `MIGRATING`) ไม่ใช่ใน `Storage_Init()` เพราะลบ 256 sector ใช้ ~12 s
ถ้าทำตอนบูตจะทำให้บูตช้าและ watchdog gap ยาว (tester ตรวจ `SUP: boot phase done` และรอ ETH แค่ 45 s) ระหว่าง migrate ให้ event ใหม่รอในคิวไว้
`STFORMAT` เปลี่ยนไปใช้ 64 KiB block erase · surge partition บน chip 2: ถ้าว่างให้สร้าง superblock ใหม่ ถ้ามีข้อมูลอื่นอยู่ให้เป็น UNFORMATTED (ไม่เขียน)

## 8. Web / API / Remote link

- `/api/status` เพิ่ม `surge{enabled, blind, counters[4][4]{surge,switching}, total_surge, mov{R120,R102,R107,R113,R119}, board_wear, last{…}}`
- `/api/surge?n=&before_seq=` ดึงประวัติ (ใหม่สุดก่อน) เหมือน events
- หน้าเว็บ: การ์ด "Surge" (ตาราง line × level แยก surge/switching, MOV ที่ควรตรวจ)
  event log เดิมจะโชว์ SURGE ได้อัตโนมัติ
- Remote link: event ใหม่ `SURGE` และ `SURGE_WEAR` ส่งทันที, `acq.surge` อยู่ใน status (RPi ข้าม `type` ที่ไม่รู้จักตาม §6.2 เดิม จึงไม่ทำให้ฝั่ง RPi พัง)
- Config: ค่าในข้อ 3–6 เก็บใน `StConfig` (ต่อบอร์ด) และแก้ได้จากหน้า System

---

## 9. ลำดับงาน (แบ่ง phase ตามวิธีทำงานเดิม; S1–S4)

| Phase | งาน | ทดสอบบน bench |
|---|---|---|
| S1 | Acquisition fast stream + decimate (TIM8, 15 cycles), พฤติกรรมเดิมต้องไม่เปลี่ยน | เทียบ RMS/THD/P/f กับ 0.9.x, ทดสอบ DMA stop, FOTA upload ระหว่างวัด |
| S2 | Surge detector + guard + classification + RAM counters + API/web | 24 h ไม่มี false trigger · ฉีด sample ปลอมผ่าน debug hook · ปิด/เปิดพัดลม 70 W ด้วยสวิตช์ของมันเอง (ต้องได้ `load_side`) · ถอด/เสียบ AMC rail (ต้องไม่มี event) |
| S3 | Storage: surge บน chip 2 (counters A/B + event ring), chip 1 layout v2 + migration, rate limit, remote event | ไฟดับ/WDT reset/STFORMAT/FOTA แล้ว counter ต้องอยู่ครบ · migrate จากบอร์ด 0.9.0 + ตัดไฟระหว่าง migrate |
| S4 | ปรับ Level, เกณฑ์ `cm_suspect` และตาราง wear index (t_clip → กระแส) จากข้อมูลจริง | ถ้ามี surge generator: 1 kV / 2 kV 1.2/50 µs L–N และ L/N–PE (common mode) · วัดการตอบสนองของ CT ต่อพัลส์ |

---

### 9.1 ผลต่อ tester app (`Production/tester`)
| Phase | ต้องแก้ tester ไหม | รายละเอียด |
|---|---|---|
| S1 | ไม่ต้องแก้ | API ไม่เปลี่ยน ใช้ tester เดิมเป็น regression test: `ac_voltage` 200–250 V, ความถี่, `ct_load`, `relay_switch`, soak |
| S2 | ไม่บังคับ แต่ควรเพิ่ม | tester ข้าม field ที่ไม่รู้จักอยู่แล้ว · เพิ่ม `surge_quiet` (ระหว่าง soak ต้องไม่มี `surge`) และตรวจว่า event ที่เกิดช่วง relay test เป็น `switching` ทั้งหมด |
| S3 | **ต้องแก้** | `storage_ready`: ยอมรับ `MIGRATING` แล้วรอจน `READY` (ตอนนี้รอแค่ 15 s) · เพิ่มเช็ค layout = 2, `event_seq` ไม่ลดลงเทียบกับรายงานครั้งก่อนของ UID เดียวกัน, surge storage (chip 2) `READY` · boot log regex รู้จักบรรทัด migrate · `sim.py` เพิ่ม field ใหม่และ fault แบบ `MIGRATING` / surge `UNFORMATTED` · WORK-INSTRUCTION อัปเดต |

สถานะ (2026-12-07): S1–S3 เสร็จและทดสอบบน bench แล้ว PQ รายชั่วโมงอยู่ใน 0.12.3 tester รันจริงบน 0.12.2 ผ่าน และ soak 24 ชม. บน 0.12.3 ผ่าน (ดู `surge-s3-storage.md`) ที่เหลือคือ S4 (calibrate ด้วย surge generator)

## 10. การตัดสินใจ

1. ✅ **D1 ADC** (อนุมัติ 2026-12-05): fast stream 128 kHz (TIM8, 15 cycles) + decimate ×20 + software detection (ข้อ 2),
   มี build flag `ACQ_FAST` ไว้เทียบกับแบบเดิม · แผนสำรองถ้าความแม่นไม่ผ่าน: 64 kHz + sampling ยาวขึ้น
2. ✅ **D2 Level** (อนุมัติ 2026-12-05): ใช้ t_over แทนเวลา saturate (ข้อ 4), default 50 µs, เก็บค่าดิบทุก event เพื่อคำนวณ Level ใหม่ย้อนหลังได้
3. ✅ **D3 Origin / MOV stress** (อนุมัติ 2026-12-05): `incoming / load_side / unknown` + counter Level 3–4 ต่อ MOV (R120, R102, R107, R113, R119) + ช่วง "blind" เมื่อทุก line OFF (ข้อ 5)
4. ❌ **D4 Relay timing** ตัดออก (2026-12-05) ใช้ contact check เดิม (ข้อ 6)
5. ✅ **D5 Counter reset** (2026-12-05, **แก้ 2026-12-12**): เดิมไม่มี reset เลย แก้เป็น reset ได้ทาง serial USART6 เท่านั้น (`CLRSURGE`, fw 0.13.2, ข้อ 7) เพราะ wear ปลอมจากการสับเบรกเกอร์บนโต๊ะ
6. ✅ **D6 Remote** (อนุมัติ 2026-12-05): event `SURGE` + `SURGE_WEAR` และ `acq.surge` ใน status ให้ RPi เก็บประวัติของ site ไว้ต่อเนื่องแม้บอร์ดจะถูกเปลี่ยน (อัปเดต remote-link-protocol.md ใน S3 แล้วแจ้งทีม RPi)
7. ✅ **D7 Common mode** (อนุมัติ 2026-12-05): event type `cm_suspect` จากหลักฐานทางอ้อม (ON+OFF line พร้อมกัน, CT spike, DIAG) ทำใน S2 จูนใน S4 ไม่นับเข้า MOV stress (ข้อ 5.2) · ฮาร์ดแวร์รุ่นถัดไป: เพิ่ม AMC3330 วัด N–PE
8. ✅ **D8 Wear index** (อนุมัติ 2026-12-06): `board_wear` ใช้ wear index ถ่วงน้ำหนักด้วย t_clip แทนการนับ L3/L4 (ข้อ 5.1) ตาราง placeholder, calibrate ใน S4

## 11. เอกสารอื่นที่ต้องอัปเดตตาม
- `SmartSwitch_DesignDoc/02_Hardware_Blocks/05_AC_Voltage_AMC3330.md`: divider ยังเป็น 6 × 499k + 7.5k (ต้องเป็น 4 × 499k + 4.99k ตาม schematic) และเพิ่ม τ ของ input filter
- `docs/phase3-acquisition.md`, `docs/architecture/tasks/acquisition.md`: TIM8, sampling time, decimation
- `docs/web-status-api.md`, `docs/remote-link-protocol.md`: field และ event ใหม่
- `SmartSwitch_DesignDoc/05_Verification/01_Open_Items.md`: ข้อเสนอฮาร์ดแวร์รุ่นถัดไป AMC3330 วัด N–PE + ป้องกัน L/N–PE (ข้อ 5.2)
- `SURGE_DETECTION_SPEC.md`: เลิกใช้หรือทำเครื่องหมายว่า superseded โดยเอกสารนี้

## ตัวกรอง surge ปลอม (fw 0.13.2)

พบบนโต๊ะทดสอบ 2026-12-11/12: สับเบรกเกอร์ขณะพัดลมหมุน (แรงดันย้อนจากมอเตอร์, หน้าสัมผัส bounce) ถูกนับเป็น L4 (+100 % ต่อครั้ง)
และวงจรวัดที่ผิดปกติทำให้เกิด event ทุกรอบไฟ 5,000 ครั้งใน 2 นาที firmware 0.13.2 พักทุก record แรงดันไว้ 1 s
(หรือจนพัก 8 รายการ) ก่อนจัดประเภท (`acquisition.c`, ฝั่ง task) จึงดูได้ทั้งก่อนและหลัง event:

| ประเภทใหม่ | เงื่อนไข | ผล |
|---|---|---|
| `mains_edge` (5) | แรงดัน supply (line ที่สั่ง ON สูงสุด) ต่ำกว่า 50 % ในครึ่งรอบใดก็ได้ ตั้งแต่ 1 s ก่อน event จนถึงตอนจัดประเภท | บันทึก, นับใน `mains_edge`, **ไม่เพิ่ม wear** |
| `meas_fault` (6) | event ติดกัน ≥ 8 ครั้งบน line เดียวกัน ห่างกันเป็นทวีคูณของ 10 ms (±1.5 ms, ไม่เกิน 60 ms) | บันทึก, นับใน `meas_fault`, **ไม่เพิ่ม wear** |

- ลำดับ: `test` > `switching` > `meas_fault` > `mains_edge` > `cm_suspect` > `surge`
- ฟ้าผ่าหลายลูก (multi-stroke) ห่างกันไม่สม่ำเสมอ 20–100 ms และมักน้อยกว่า 8 ครั้ง จึงไม่เข้าเงื่อนไข `meas_fault`
- ข้อแลกเปลี่ยน: surge จริงที่มาพร้อมไฟดับ/ไฟกลับในช่วง 1 s จะไม่ถูกนับเป็น wear (ยังเห็นใน event log)
- switching window ตรวจ latch write 4 ครั้งล่าสุด (event มาถึงช้าได้ถึง 1 s)
- DIAG ที่ใช้ตัดสิน `cm_suspect` อ่านทันทีที่ task รับ record (flag `SURGE_RAW_DIAG`) ไม่ใช่ตอนจัดประเภท

DIAG debounce (0.13.2): อ่านทุก 10 ms ต่ำติดกัน 3 ครั้ง = fault, สูงติดกัน 10 ครั้ง = OK; ต่ำสั้น 1–2 ครั้งนับใน
`amc_diag_glitch`, EXTI falling edge นับใน `amc_diag_edges` (ถ้าเกิน 16 edge ใน 10 ms ปิด EXTI ไว้จนรอบถัดไป)
