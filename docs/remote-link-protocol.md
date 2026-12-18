# SmartSwitch Remote Link: protocol ระหว่างบอร์ดกับ RPi (port 9001)

> **สถานะ: protocol 1, มีใน firmware ตั้งแต่ 0.9.0 (2026-11-26)** ทดสอบกับบอร์ดจริงด้วยโปรแกรมจำลอง RPi แล้ว (หัวข้อ 13)
> **อัปเดตล่าสุด: firmware 0.12.3 (2026-12-07)** `proto` ยังเป็น 1 เหมือนเดิม สิ่งที่เพิ่มตั้งแต่ 0.9.0 สรุปไว้ในหัวข้อ 14
> ถ้าส่วนไหนไม่สะดวกฝั่ง RPi ให้แจ้งกลับมาได้ เราปรับได้ (เพิ่ม field ได้โดยไม่เปลี่ยน `proto`)

## 1. ภาพรวม

```
NARIT server  ⇄  (4G)  ⇄  RPi4: โปรแกรมของทีม RPi       ⇄  (LAN ในตู้)  ⇄  SmartSwitch
                           เปิด TCP server ที่ port 9001  ←── บอร์ดเป็นฝ่ายต่อเข้ามา
```

- **บอร์ดเป็น client, RPi เป็น server** บอร์ดหา RPi เองโดย scan ช่วง IP (หัวข้อ 3)
  RPi ไม่ต้องรู้ IP ของบอร์ด
- เชื่อมต่อแล้วเปิดค้างไว้เส้นเดียว ข้อมูลขึ้นและคำสั่งลงใช้เส้นเดียวกัน
- บอร์ดส่ง**สถานะครบทุกค่า**ทุก 1 วินาที และส่ง **event** ทันทีเมื่อเกิดเหตุการณ์
- RPi สั่งรีเลย์ ขอ waveform ขอประวัติ และตั้งเวลาให้บอร์ดได้
- ส่วน RPi → NARIT เป็นของทีม RPi ทั้งหมด บอร์ดไม่รู้จัก NARIT
- หน้าเว็บของบอร์ด (port 80) ยังใช้ได้ตามปกติสำหรับคนที่เข้ามาดูหรือสั่งเอง

## 2. รูปแบบข้อความ

- TCP, ข้อความละหนึ่งบรรทัด: **JSON (UTF-8) จบด้วย `\n`** (แบบ JSON Lines)
- ทุกข้อความมี `"t"` บอกชนิดข้อความ
- ข้อความจาก RPi ยาวได้ไม่เกิน **1024 bytes** ต่อบรรทัด (ถ้าเกิน บอร์ดตอบ `error` แล้วตัดการเชื่อมต่อ)
- ข้อความจากบอร์ดยาวได้ถึงประมาณ 8 KB (ข้อความ `status` ปัจจุบันประมาณ 3.4 KB)
- คำขอจาก RPi มี `"id"` ที่ RPi ตั้งเอง (string 1–32 ตัวอักษร ไม่ซ้ำกัน) คำตอบจากบอร์ดจะมี `id` เดียวกัน
- field ที่ไม่รู้จักให้ข้ามไป ทั้งสองฝั่ง (เพื่อให้เพิ่ม field ในอนาคตได้โดยไม่พัง)
- ค่าที่อ่านไม่ได้หรือไม่น่าเชื่อถือจะเป็น `null` เสมอ ห้ามแปลง `null` เป็น 0

## 3. การหา RPi (scan)

| ค่าตั้ง | ค่าเริ่มต้น | หมายเหตุ |
|---|---|---|
| ช่วง IP | `.10` ถึง `.20` | ใน subnet เดียวกับที่บอร์ดได้จาก DHCP เช่นบอร์ดได้ `192.168.1.57/24` จะ scan `192.168.1.10`–`192.168.1.20` |
| port | `9001` | |
| IP ตายตัว | ไม่ตั้ง | ถ้าตั้ง บอร์ดต่อ IP นั้นอย่างเดียว ไม่ scan |

ค่าทั้งหมดแก้ได้จากหน้าเว็บของบอร์ด **แท็บ Network → Remote link settings** (ต้อง sign in และใส่รหัสผ่านอีกครั้ง)
โดยไม่ต้อง update firmware บันทึกแล้วบอร์ดตัดการเชื่อมต่อเดิม (ถ้ามี) แล้ว scan ใหม่ทันที

**บอร์ดใหม่ยังไม่มี shared key จึงไม่เชื่อมต่อ (สถานะ `NO_KEY`)** จนกว่าจะตั้ง key ที่หน้าเว็บ

ขั้นตอนของบอร์ด
1. ลอง IP ที่เชื่อมต่อสำเร็จครั้งล่าสุดก่อน (ถ้ามี)
2. ไล่ทีละ IP ในช่วง รอ connect ไม่เกิน 500 ms ต่อ IP
3. ต่อได้แล้วทำ handshake (หัวข้อ 4) ถ้าไม่ผ่าน ตัดแล้วไป IP ถัดไป
4. ครบช่วงแล้วไม่เจอ รอ 10 วินาที แล้วเริ่มใหม่
5. หลุดเมื่อไร (รวมถึงตอนบอร์ดรีสตาร์ท) เริ่มข้อ 1 ใหม่

**ข้อกำหนดฝั่ง RPi:** รับการเชื่อมต่อได้ครั้งละหนึ่งบอร์ดต่อตู้ ถ้ามีการเชื่อมต่อใหม่จากบอร์ดเดิม (MAC เดียวกัน)
ที่ผ่าน handshake แล้ว ให้ปิดเส้นเก่าทิ้ง (เส้นเก่าอาจค้างอยู่หลังบอร์ดรีสตาร์ท)

> แนะนำ: ถ้า router จอง IP ให้ RPi ได้ (DHCP static lease) ให้จองไว้ในช่วง .10–.20 จะหาเจอเร็วที่สุด

## 4. Handshake (ยืนยันตัวตนทั้งสองฝ่าย)

ทั้งสองฝ่ายมี **shared key** เดียวกัน (ASCII ที่พิมพ์ได้ 16–64 ตัว ไม่มีช่องว่าง ตั้งที่หน้าเว็บของบอร์ด และในค่าตั้งของโปรแกรม RPi)
หน้าเว็บไม่แสดง key ที่ตั้งไว้ (บอกแค่ว่าตั้งแล้วหรือยัง)
key ไม่ถูกส่งบนสาย ใช้ HMAC-SHA256 พิสูจน์ว่ารู้ key

```
บอร์ด → RPi   {"t":"hello","proto":1,"device":"smartswitch","mac":"02:1D:51:08:57:A2",
               "fw":"0.9.0","nonce":"<32 hex สุ่ม>"}
RPi → บอร์ด   {"t":"auth","nonce":"<32 hex สุ่ม>","proof":"<64 hex>"}
บอร์ด → RPi   {"t":"auth_ok","proof":"<64 hex>","status_interval_s":1}
              หรือ {"t":"auth_fail"} แล้วบอร์ดตัดการเชื่อมต่อ
```

```
proof ของ RPi   = hex( HMAC_SHA256(key, "SSW1-RPI:"   + nonce_board + ":" + nonce_rpi) )
proof ของบอร์ด = hex( HMAC_SHA256(key, "SSW1-BOARD:" + nonce_rpi   + ":" + nonce_board) )
```

- hex ตัวพิมพ์เล็ก, nonce เป็น hex 32 ตัว (16 bytes) จาก random generator
- RPi ต้องตรวจ `proof` ของบอร์ด ถ้าไม่ตรงให้ปิดการเชื่อมต่อ (อาจเป็นอุปกรณ์ที่ปลอมตัว)
- handshake ต้องเสร็จภายใน 5 วินาที นับจากต่อ TCP ได้
- `proto` ไม่ตรงกับที่ RPi รองรับ ให้ RPi ปิดการเชื่อมต่อ
- หลัง handshake ข้อความไม่ได้เข้ารหัส (อยู่ใน LAN ของตู้เท่านั้น) ห้าม port-forward port 9001 ออกอินเทอร์เน็ต

## 5. การรักษาการเชื่อมต่อ

- บอร์ดส่ง `status` ทุก `status_interval_s` วินาที (ค่าเริ่มต้น 1) ถ้า RPi ไม่ได้รับอะไรเลยนาน 5 วินาที ถือว่าหลุด
- RPi ต้องส่งข้อความอะไรก็ได้อย่างน้อยทุก 15 วินาที ถ้าไม่มีอะไรจะส่งให้ส่ง `{"t":"ping","id":"..."}`
  บอร์ดตอบ `{"t":"pong","id":"..."}` ถ้าบอร์ดไม่ได้รับอะไรจาก RPi นาน 30 วินาที บอร์ดตัดแล้ว scan ใหม่
- **การเชื่อมต่อหลุดไม่ทำให้รีเลย์เปลี่ยน** บอร์ดคงสถานะรีเลย์ไว้ตามเดิมเสมอ

**สิ่งที่ RPi ต้องรู้: ตอนไฟ 24 V ดับ บอร์ดตัดไฟวงจร Ethernet เพื่อประหยัดแบต** การเชื่อมต่อจะหลุด
จนกว่าไฟ 24 V กลับมา บอร์ดพยายามส่ง event `SUPPLY` (present = false) ก่อนตัด แต่ไม่รับประกัน
ถ้าหลุดโดยที่ `status` ล่าสุดมี `power.vin_detect = 0` หรือ `power.mode` ไม่ใช่ `MAINS` แปลว่าไฟ 24 V ดับ

## 6. ข้อความจากบอร์ด

### 6.1 `status` (ทุก 1 วินาที)

```json
{"t":"status","seq":1234,"unix":1795600000,"data":{ ...เหมือน GET /api/status ทุกประการ... }}
```

- `seq` นับขึ้นทีละ 1 ต่อการเชื่อมต่อ (เริ่ม 1 ใหม่ทุกครั้งที่ต่อ) ใช้ตรวจว่าข้อความหาย
- `unix` เวลาของบอร์ด (วินาที UTC) หรือ `null` ถ้าบอร์ดยังไม่เคยได้รับเวลาจาก RPi (ดู `time` ในหัวข้อ 7.4)
- `data` คือข้อมูลชุดเดียวกับที่หน้าเว็บใช้ ครบทุกค่า ความหมายของแต่ละ field อยู่ในหัวข้อ 9

### 6.2 `event` (ส่งทันทีเมื่อเกิด)

```json
{"t":"event","seq":5821,"unix":1795600123,"up_s":3605,"type":"SUPPLY","present":false}
```

- `seq` เลขลำดับของ event log บนบอร์ด (เก็บใน flash ไม่ reset ตอนรีสตาร์ท) RPi ใช้ตรวจว่าพลาด event ไหนไป
  แล้วขอย้อนหลังด้วย `get events` ได้
- `unix` อาจเป็น `null` ถ้าตอนเกิด event บอร์ดยังไม่รู้เวลา ใช้ `up_s` (วินาทีนับจากบูต) แทน

| `type` | field เพิ่มเติม | ความหมาย |
|---|---|---|
| `BOOT` | `reset_cause`, `reset_count`, `safe_mode` | บอร์ดบูต (รวมถึง watchdog reset) |
| `RELAY` | `request_id`, `action`, `channels`, `outcome`, `source`, `actor` | คำสั่งรีเลย์ทำเสร็จ (`APPLIED`) หรือล้ม (`FAILED`) `source` = `REMOTE` / `WEB` / `BUTTON` / `SERIAL` / `SYSTEM` `actor` มีเฉพาะคำสั่ง REMOTE ของการเชื่อมต่อนี้ (อื่นๆ เป็น `null`) |
| `REMOTE_CMD` | `request_id`, `actor` | บอร์ดรับคำสั่ง REMOTE (บันทึก `actor` 8 ตัวอักษรแรกไว้ใน flash) |
| `REMOTE_LINK` | `connected`, `peer` | การเชื่อมต่อกับ RPi เริ่ม / จบ (เห็นเมื่อขอย้อนหลังด้วย `get events`) |
| `RULE_C` | `channels` | ไฟ 24 V หายระหว่าง power-cycle บอร์ดจบ cycle ของช่องเหล่านี้ที่ ON (ดู 8.3; ก่อน 0.13.0 = คืนทุกช่องที่ OFF เป็น ON) |
| `RELAY_RESTORE` | `backup_valid`, `off_channels`, `lost_channels` | (0.13.0) ตอนบูต ชิปคุมรีเลย์เสียไฟไปแล้ว (`lost_channels`) บอร์ดคืนช่อง `off_channels` เป็น OFF จากค่าที่จำไว้ ถ้า `backup_valid` = false ทุกช่องเป็น ON |
| `SUPPLY` | `present` | ไฟ 24 V มา (`true`) / หาย (`false`) |
| `POWER_MODE` | `from`, `to` | `MAINS` / `BACKUP` / `LOW_POWER` |
| `PQ` | `kind`, `duration_ms`, `extreme_v_x10` | ไฟ AC ตก (`SAG`), เกิน (`SWELL`), ดับ (`INTERRUPTION`) `extreme_v_x10` = แรงดันต่ำสุด/สูงสุด ×10 |
| `CONTACT` | `channel` (1–4), `state` | ผลตรวจหน้าสัมผัสรีเลย์: `OK`, `NO_VOLTAGE`, `STUCK_ON`, `UNKNOWN` |
| `CT_REVERSED` | `set` | CT ใส่กลับด้าน (`true`) / แก้แล้ว (`false`) |
| `CONFIG` | `remote` | ค่าตั้งของบอร์ดเปลี่ยน (`remote: true` = ค่าตั้ง remote link) |
| `FORMAT` | — | storage ถูก format |
| `FIRMWARE` | `state`, `result`, `version` | ขั้นตอนและผลการ update firmware: `result` = `NONE`, `COMMITTED`, `ROLLED_BACK`, `INSTALL_FAILED`, `RESTORED`, `REPAIRED` |
| `SURGE` | `surge_seq16`, `kind`, `origin`, `level`, `lines`, `negative`, `on`, `movs`, `cm`, `peak_v_x10` หรือ `collapsed`, `t_over_us`, `t_clip_us` | ตรวจพบ surge (fw ≥ 0.12.0) `kind` = `surge` / `switching` (จากการสั่งรีเลย์) / `cm_suspect` (สงสัย common mode) / `test` (self-test ในโรงงาน **ไม่นับ**) / `collapsed` (เกิน 20 ครั้ง/นาที/ช่อง: จำนวนที่ไม่ได้บันทึกแยกอยู่ใน `collapsed` แต่นับในตัวนับครบ) / `mains_edge` (fw ≥ 0.13.2: เกิดตอนไฟเข้าหรือไฟหาย **ไม่นับ wear**) / `meas_fault` (fw ≥ 0.13.2: เกิดซ้ำทุกรอบไฟ = วงจรวัดผิดปกติ **ไม่นับ wear**) `origin` = `incoming` / `load_side` / `unknown`, `level` 1–4 (0 = CT spike หรือ collapsed), `lines`/`on` = รายการช่อง, `peak_v_x10` ≈ 4950 แปลว่าแรงดัน clip (เกินที่วัดได้) `surge_seq16` = 16 บิตล่างของเลข surge บนบอร์ด ข้อมูลเต็มขอได้จาก `GET /api/surge` ของบอร์ด |
| `WATCHDOG` | `task`, `age_ms`, `at_up_s` | ส่งตอน boot เมื่อรอบก่อนหน้าบอร์ด reset เพราะ watchdog (fw ≥ 0.12.4): task ที่หยุดตอบ (`none` = boot ไม่เสร็จ), อายุ heartbeat ตอนนั้น, uptime ตอนนั้น ควรแจ้งทีม SmartSwitch |
| `SURGE_WEAR` | `board_wear`, `worst_ppm`, `mov` | ระดับการสึกของ MOV ขึ้น (`WARN` 50 %, `REPLACE_BOARD` 100 %; ล้างได้ทาง serial ที่บอร์ดเท่านั้น) **`REPLACE_BOARD` = ต้องเปลี่ยนบอร์ด** |
| `CHANNELS` | `old`, `new`, `old_mask`, `new_mask`, `source`, `released` | fw ≥ 0.14.0: ชุดช่องที่เปิดใช้ (channel enable) เปลี่ยน `source` = `WEB` / `SERIAL` / `REMOTE` / `SYSTEM` (`SYSTEM` และ `old` = `new` = บอร์ดคืนไฟช่องที่ปิดใช้งานเอง เช่นตอนบูต) `released` = ช่องที่ถูกคืนไฟ (load ON) เพราะการเปลี่ยนนี้ |
| `SURGE_CLEAR` | `board_wear_before`, `worst_ppm_before`, `surges_before`, `surge_seq` | fw ≥ 0.13.2: ตัวนับ surge และ wear ถูกล้างด้วยคำสั่ง serial ที่บอร์ด (ทำในโรงงานหลังทดสอบ) ถ้าเห็นในตู้ที่ติดตั้งแล้วแปลว่ามีคนต่อสายที่บอร์ด |

event ชนิดที่บอร์ดรุ่นใหม่กว่าอาจเพิ่มเข้ามาจะมี `type` ที่ไม่อยู่ในตารางนี้ ให้เก็บหรือข้ามไป อย่าถือเป็น error

### 6.3 คำตอบของคำขอ

- `ack`, `result`: ดูหัวข้อ 7.1
- `data`: คำตอบของ `get` (7.2)
- `pong`, `error`: ดู 5 และ 10

### 6.4 `net_query` ถามสถานะอินเทอร์เน็ต (fw ≥ 0.13.2)

```json
{"t":"net_query","id":"b17"}
```

บอร์ดส่งข้อความนี้**เฉพาะเมื่อ RPi เคยส่ง `net` (7.5) มาแล้วใน session นั้น** (RPi รุ่นที่ยังไม่รองรับจะไม่ได้รับเลย)
ทุก 60 วินาที และทันทีเมื่อช่างเปิดหน้า NET บนจอ OLED RPi ตอบด้วย `net` พร้อม `id` เดียวกัน
(ถ้า RPi ส่ง `error` กลับมา บอร์ดไม่ตอบ)

## 7. คำขอจาก RPi

### 7.1 `relay` สั่งรีเลย์

```json
{"t":"relay","id":"narit-000123","action":"POWER_CYCLE","channels":[2],"duration_s":10,
 "actor":"operator:somchai","reason":"camera hang"}
```

| field | ค่า | หมายเหตุ |
|---|---|---|
| `action` | `SET_ON`, `SET_OFF`, `POWER_CYCLE`, `CANCEL_CYCLE` | ดู 8.1 |
| `channels` | array ของ 1–4 เช่น `[1,3]` | ห้ามว่าง ห้ามซ้ำ |
| `duration_s` | 1–600 | เฉพาะ `POWER_CYCLE` ไม่ใส่ = 10 วินาที |
| `actor` | string ไม่เกิน 32 ตัว | **บังคับ** ใครหรืออะไรเป็นผู้สั่ง เช่น `operator:<ชื่อ>`, `ai:<ชื่อระบบ>` |
| `reason` | string ไม่เกิน 64 ตัว | ไม่บังคับ แต่ควรใส่ |

บอร์ดตอบสองจังหวะ

```json
{"t":"ack","id":"narit-000123","ok":true,"request_id":88}
{"t":"result","id":"narit-000123","request_id":88,"state":"APPLIED","reason":null}
```

- `ack` มาทันที บอกว่ารับคำสั่งหรือไม่ ถ้า `ok:false` จะมี `"error"` (ดูตารางล่าง) และไม่มี `result` ตามมา
- `result` มาเมื่อทำเสร็จ (ปกติไม่ถึง 1 วินาที) `state`:
  - `APPLIED` สำเร็จ (สำหรับ `POWER_CYCLE` = เริ่มตัดไฟแล้ว ไฟกลับมาเองเมื่อครบเวลา ดู `control.cycle_remaining_s` ใน status)
  - `FAILED` ทำไม่สำเร็จ ดู `reason`
  - `SUPERSEDED` ถูกคำสั่งที่ใหม่กว่ายกเลิก (เช่นสั่ง `SET_ON` ระหว่าง power-cycle)
  - `REJECTED` ถูกปฏิเสธตอนลงมือทำ เช่นไฟ 24 V หายไประหว่างนั้น (`reason` = `NO_COIL_SUPPLY`, `STATE_UNKNOWN`)
  - `UNKNOWN` บอร์ดไม่มีผลของคำสั่งนี้แล้ว ให้ดู `control.effective` ใน status

| `error` ใน `ack` | ความหมาย | RPi ควรทำอะไร |
|---|---|---|
| `LOCAL_CONTROL` | มีคนกดปุ่มอยู่หน้าตู้ (โหมดปุ่ม) **ปุ่มมีอำนาจเหนือคำสั่งจากระยะไกล** | แจ้งผู้สั่ง แล้วลองใหม่ภายหลัง (`control.local_lock` ใน status บอกสถานะนี้) |
| `NO_COIL_SUPPLY` | ไม่มีไฟ 24 V สำหรับ coil รีเลย์ | แจ้งผู้สั่ง |
| `STATE_UNKNOWN` | บอร์ดยังอ่านสถานะรีเลย์ไม่ได้ | ลองใหม่ภายหลัง |
| `RATE_LIMIT` | สั่งถี่เกินกำหนด (ดู 8.2) | รอแล้วค่อยลองใหม่ ห้ามวนลูปส่งซ้ำทันที |
| `INVALID` | field ผิด เช่น channel ไม่อยู่ใน 1–4 หรือไม่มี `actor` | แก้โปรแกรม |
| `BUSY` | คิวคำสั่งเต็มชั่วคราว | ลองใหม่หลัง 1 วินาที |

**ส่งซ้ำได้อย่างปลอดภัย:** ถ้าส่ง `relay` ด้วย `id` เดิมซ้ำ (เช่นไม่ได้ `ack` เพราะเน็ตกระตุก) บอร์ดจะ**ไม่ทำซ้ำ**
แต่ตอบ `ack` / `result` เดิมกลับไป บอร์ดจำ `id` ล่าสุดได้ 32 รายการ ภายในการเชื่อมต่อเดียวกัน
ถ้าการเชื่อมต่อหลุดก่อนได้ `result` ให้ดูผลจาก event `RELAY` (ขอย้อนหลังด้วย `get events`) หรือจาก
`control.effective` ใน status แทนการส่งซ้ำ

### 7.1b `channels` อ่าน / ตั้งช่องที่ติดตั้งจริง (fw ≥ 0.14.0)

บอร์ดบางรุ่นประกอบมาไม่ครบ 4 ช่อง (ไม่มีรีเลย์และ AMC3330 บางช่อง) ช่องที่ปิดใช้งาน (disabled) ไม่รับคำสั่งรีเลย์
ไม่วัดแรงดัน ไม่ถูกใช้เป็นสาย reference ของกำลังไฟฟ้า ไม่ตรวจ surge / contact / DIAG และโหลดได้ไฟตลอด (NC)

```json
{"t":"channels","id":"c1"}
{"t":"channels","id":"c2","actor":"tester","enabled":[3,4]}
{"t":"channels","id":"c3","actor":"tester","enabled_mask":12}
```

- ไม่มี `enabled` / `enabled_mask` = อ่านอย่างเดียว ถ้าจะตั้งค่าใส่อย่างใดอย่างหนึ่ง (รายการช่อง 1–4 หรือ mask 0–15, bit 0 = CH1) และต้องมี `actor`
- ตอบ `{"t":"ack","id":"c2","ok":true,"enabled_mask":12,"enabled":[3,4],"released":[1]}` (`released` มีเฉพาะตอนตั้งค่า
  = ช่องที่บอร์ดคืนไฟให้โหลดก่อนปิดใช้งาน) ถ้าล้มเหลว `"ok":false,"error":"..."` พร้อม `enabled_mask` ที่ใช้อยู่จริง
- error: `INVALID`, `LOCAL_CONTROL` (โหมดปุ่มหน้าตู้), `STATE_UNKNOWN`, `STORAGE` (flash เขียนไม่ได้: ไม่เปลี่ยน), `I2C`, `BUSY`, `TIMEOUT`
- ไม่นับใน rate limit ของ `relay` มีผลทันที เก็บใน flash และบันทึก event `CHANNELS` (และ `REMOTE_CMD` `request_id` 0 พร้อม `actor`)
- คำสั่ง `relay` ที่มีช่องปิดใช้งานถูกปฏิเสธด้วย `CHANNEL_DISABLED`; ใน status: `channels.enabled_mask`, `acq.ac[n].state` = `DISABLED`
- การเปลี่ยนนี้ (และค่าตั้งอื่นที่ไม่ใช่ remote link) ไม่ตัดการเชื่อมต่อ remote link อีกแล้ว

### 7.2 `get` ขอข้อมูล

```json
{"t":"get","id":"g1","what":"waveform"}
```

| `what` | พารามิเตอร์ | คำตอบ `{"t":"data","id":...,"what":...,"data":...}` |
|---|---|---|
| `status` | — | เหมือน `status` แต่ส่งทันที |
| `waveform` | — | รูปคลื่นแรงดันและกระแส 1 cycle ล่าสุด (128 จุด) เหมือน `GET /api/waveform` |
| `events` | `n` (1–50, ค่าเริ่มต้น 20), `before_seq` (ไม่บังคับ) | `{"last_seq":..,"events":[..]}` ใหม่สุดก่อน ใช้ `before_seq` = `seq` ของรายการสุดท้ายเพื่อไล่ย้อนหลังทีละหน้า แต่ละรายการรูปแบบเดียวกับ 6.2 (ไม่มี `"t"`) |
| `history` | `offset` (ค่าเริ่มต้น 0), `n` (1–120, ค่าเริ่มต้น 60) | ประวัติรายนาทีใน RAM สูงสุด 24 ชั่วโมง ดู 9.3 |
| `fw` | — | ข้อมูล firmware และผล update ล่าสุด เหมือน `GET /api/fw/status` |

> ประวัติระยะยาวใน flash (รายนาที ~91 วัน และรายชั่วโมง ~7.5 ปี, fw ≥ 0.12.3) ยังขอผ่าน remote link ไม่ได้
> ตอนนี้ให้ RPi ขอจาก HTTP ของบอร์ดใน LAN ตู้: `GET http://<บอร์ด>/api/history?range=...` (ดู 9.4)

### 7.3 `ping`

`{"t":"ping","id":"p1"}` → `{"t":"pong","id":"p1"}`

### 7.4 `time` ตั้งเวลาให้บอร์ด

```json
{"t":"time","id":"t1","unix":1795600000}
```

บอร์ดไม่มี NTP และอาจลืมเวลาหลังไฟดับนาน RPi **ควรส่ง `time` ทุกครั้งหลัง handshake** และทุก 1 ชั่วโมง
(ถ้าเวลาของ RPi ถูกต้อง) บอร์ดตอบ `{"t":"ack","id":"t1","ok":true}` แล้วใช้เวลานี้กับ status และ event ถัดไป
เวลาก่อนปี 2024 ถูกปฏิเสธ (`ok:false`, `INVALID`) event ที่เกิดก่อนบอร์ดได้เวลาครั้งแรกจะมี `unix: null`

### 7.5 `net` สถานะอินเทอร์เน็ตที่ RPi เห็น (fw ≥ 0.13.2)

```json
{"t":"net","id":"b17","internet":true,"server":true}
```

บอร์ด**ไม่ต่อออกนอก LAN ของตู้เอง** จึงให้ RPi บอกว่าตู้ออกอินเทอร์เน็ตได้หรือไม่ ใช้แสดงบนจอ OLED ให้ช่างหน้างาน
(ช่างไม่มีจอหรือคอมพิวเตอร์อื่น)

| field | ความหมาย |
|---|---|
| `internet` | `true` = RPi ออกอินเทอร์เน็ตได้ (RPi เลือกวิธีตรวจเอง เช่น HTTPS ไปที่ server หรือ DNS) |
| `server` | `true` = RPi ส่งข้อมูลถึง server ปลายทาง (NARIT) ได้ล่าสุด ไม่มี field นี้ = ไม่รู้ |
| `id` | ใส่ `id` ของ `net_query` ที่ตอบ หรือค่าใดก็ได้ (ไม่บังคับ) |

- RPi **ควรส่ง `net` ทันทีหลัง handshake** (หลัง `time`) และทุกครั้งที่สถานะเปลี่ยน หลังจากนั้นตอบ `net_query`
- บอร์ดไม่ตอบข้อความนี้ ค่าที่ได้ล่าสุดเก่ากว่า 3 นาทีถือว่าไม่รู้ (`?` บนจอ)
- แสดงใน status: `remote.net` = `{"internet","server","age_s"}` หรือ `null`

จอ OLED หน้า NET (128×32):

```
NET OK              <- ตัวใหญ่: NET OK / NO NET / NO PI / NO LAN / NET ?
PI OK INET OK SRV OK
IP 10.80.3.220
```

## 8. พฤติกรรมของรีเลย์ที่ทีม RPi ต้องรู้

### 8.1 ความหมายของคำสั่ง

- **ON / OFF หมายถึงไฟที่โหลด** (อุปกรณ์ปลายทาง) ไม่ใช่สถานะ coil
- `SET_OFF` ตัดไฟค้างไว้จนกว่าจะสั่ง `SET_ON` (คงอยู่แม้บอร์ดรีสตาร์ทหรือ update firmware)
- `POWER_CYCLE` ตัดไฟ `duration_s` วินาทีแล้ว**คืนไฟเอง** ใช้สำหรับ reset อุปกรณ์ที่ค้าง
- `CANCEL_CYCLE` คืนไฟทันทีให้ช่องที่กำลัง power-cycle
- สถานะจริงของแต่ละช่องดูที่ `control.effective` ใน status (`ON` / `OFF` / `UNKNOWN`)

### 8.2 ตัวจำกัดความถี่ (กันโปรแกรมอัตโนมัติสั่งรัว)

| กฎ | ค่าเริ่มต้น |
|---|---|
| แต่ละช่องเปลี่ยนสถานะจากคำสั่ง REMOTE ห่างกันอย่างน้อย | 5 วินาที |
| คำสั่ง `relay` สูงสุดต่อนาที (ทุกช่องรวมกัน) | 10 คำสั่ง |

เกินกำหนดบอร์ดตอบ `RATE_LIMIT` ค่าทั้งสองตั้งได้ที่หน้าเว็บของบอร์ด คำสั่งจากปุ่มหน้าตู้ไม่ถูกจำกัด

### 8.3 กฎที่บอร์ดทำเอง (คำสั่งจากระยะไกลไม่สามารถเปลี่ยนได้)

- **(ตั้งแต่ 0.13.0) บอร์ดจำสถานะรีเลย์ข้ามไฟดับ** ระหว่างที่ไฟ 24 V หาย ทุกโหลด ON (hardware) เมื่อไฟกลับ
  ช่องที่เคยสั่ง `SET_OFF` ไว้กลับเป็น OFF เอง **RPi ไม่ต้องสั่งซ้ำ** จำได้แม้ถอดแบตตู้ (ถ่านนาฬิกาบนบอร์ดเก็บไว้)
  ถ้าจำไม่ได้ (event `RELAY_RESTORE` `backup_valid` = false) ทุกช่องเป็น ON
- power-cycle ที่กำลังทำอยู่ตอนไฟ 24 V หาย จบที่ ON (event `RULE_C`)
- `SET_OFF` ตอนไม่มีไฟ 24 V ถูกยอมรับ (ทำงานเมื่อไฟกลับ) `POWER_CYCLE` ยังถูกปฏิเสธด้วย `NO_COIL_SUPPLY`
- ก่อน 0.13.0: ไฟ 24 V ดับแล้วกลับมา ทุกช่องกลับเป็น ON และ `SET_OFF` ตอนไม่มี 24 V ถูกปฏิเสธ
- **โหมดปุ่มหน้าตู้ชนะเสมอ** ระหว่างที่มีคนใช้ปุ่ม คำสั่งจากระยะไกลถูกปฏิเสธด้วย `LOCAL_CONTROL`
  และกลับมาใช้ได้เมื่อไม่มีการกดปุ่ม 10 วินาที
- คำสั่งจากระยะไกล**ไม่ต้องใส่รหัสผ่าน** (ต่างจากหน้าเว็บ) เพราะการเชื่อมต่อผ่าน handshake แล้ว
- event log บนบอร์ดเก็บ `actor` ได้ 8 ตัวอักษรแรก (event `REMOTE_CMD`) และไม่เก็บ `reason`
  **ฝั่ง RPi หรือ NARIT ต้องเก็บ log ของคำสั่งฉบับเต็มเอง** (ใครสั่ง สั่งอะไร เพราะอะไร ผลเป็นอย่างไร)

## 9. ความหมายของข้อมูลใน `status.data`

ตัวเลขส่วนใหญ่เป็นจำนวนเต็มพร้อมหน่วยในชื่อ field: `_x10` = ค่า ×10, `_x100`, `_x1000` เช่นกัน,
`_mhz` = มิลลิเฮิรตซ์, `_mv` / `mv_` = มิลลิโวลต์, `_dw` = เดซิวัตต์ (×0.1 W), `_mwh` = มิลลิวัตต์-ชั่วโมง

### 9.1 field หลักที่ NARIT น่าจะใช้

| field | หน่วย / ค่า | ความหมาย |
|---|---|---|
| `fw.version`, `fw.uptime_ms` | string, ms | เวอร์ชัน firmware, เวลาตั้งแต่บูต (ลดลง = บอร์ดรีสตาร์ท) |
| `control.effective[4]` | `ON`/`OFF`/`UNKNOWN` | **สถานะไฟของโหลด CH1–CH4** |
| `control.commanded[4]` | `ON`/`OFF`/`UNKNOWN` | (0.13.0) คำสั่งที่แต่ละช่องจำไว้ ต่างจาก `effective` เฉพาะตอนไม่มีไฟ 24 V |
| `control.retain_note` | string | (0.13.0) ตอนบูตได้สถานะรีเลย์มาจากไหน |
| `control.cycle_remaining_s[4]` | s | เวลาที่เหลือของ power-cycle (0 = ไม่ได้ cycle) |
| `control.coil_supply` | bool | มีไฟ 24 V สำหรับสั่งรีเลย์ |
| `control.local_lock` | bool | มีคนใช้โหมดปุ่มหน้าตู้อยู่ (สั่งจากระยะไกลไม่ได้) |
| `control.available`, `control.state_known` | bool | ระบบสั่งรีเลย์พร้อม, รู้สถานะรีเลย์แน่นอน |
| `power.mode` | `MAINS`/`BACKUP`/`LOW_POWER` | ใช้ไฟ 24 V / ใช้แบต / แบตใกล้หมด |
| `power.vin_detect` | 0/1 | มีไฟ 24 V เข้า |
| `vbat.mv_est` | mV | แรงดันแบต (ประมาณ ยังไม่ calibrate) **ข้อจำกัด: บอร์ดรุ่นนี้ตรวจไม่ได้ว่าถอดแบตออกหรือไม่** |
| `acq.ac[4].v_x10` | V ×10 | แรงดัน AC ของแต่ละช่อง (`state` ไม่ใช่ `VALID` → `null`) |
| `acq.ct.ma` | mA | กระแสรวมของตู้ (CT ตัวเดียวที่สายป้อน) |
| `acq.pq.freq_mhz` | mHz | ความถี่ไฟ เช่น 49970 = 49.97 Hz |
| `acq.pq.p_dw`, `s_dva`, `q_dvar` | ×0.1 W / VA / var | กำลังจริง / ปรากฏ / รีแอกทีฟ |
| `acq.pq.pf_x1000` | ×0.001 | power factor |
| `acq.pq.energy_mwh` | mWh | พลังงานสะสม (เก็บใน flash ไม่หายตอนรีสตาร์ท) |
| `acq.pq.v_thd_x10`, `i_thd_x10` | % ×10 | THD แรงดัน / กระแส |
| `acq.pq.v_h_x10[24]`, `i_h_x10[24]` | % ×10 | ฮาร์มอนิก h2–h25 |
| `acq.pq.events` | count และ `last` | จำนวนครั้งไฟตก/เกิน/ดับ และเหตุการณ์ล่าสุด |
| `acq.pq.contact[4]` | `OK`/`NO_VOLTAGE`/`STUCK_ON`/`UNKNOWN` | ผลตรวจหน้าสัมผัสรีเลย์ (รีเลย์ติดค้าง) |
| `acq.pq.ct_reversed` | bool | CT ใส่กลับด้าน |
| `sys.reset_cause`, `sys.reset_count` | string, count | สาเหตุการรีสตาร์ทล่าสุด |
| `sys.safe_mode` | bool | บอร์ดรีสตาร์ทซ้ำบ่อยจนเข้า safe mode ต้องมีคนตรวจ |
| `storage.state` | `READY` / อื่นๆ | flash เก็บข้อมูลทำงานปกติ (`MIGRATING` ไม่กี่วินาทีหลังบูตแรกของ fw 0.12.2 ขึ้นไป) |
| `surge.total`, `surge.switching`, `surge.cm_suspect` | count | จำนวน surge / switching transient / สงสัย common mode (fw ≥ 0.12.0) นับตั้งแต่ล้างครั้งล่าสุด: ตั้งแต่ 0.13.2 ล้างได้ทาง serial ที่บอร์ดเท่านั้น (event `SURGE_CLEAR`) |
| `surge.mains_edge`, `surge.meas_fault`, `surge.clears` | count | fw ≥ 0.13.2: event ตอนไฟเข้า/หาย, event วงจรวัดผิดปกติ (ทั้งสองไม่นับ wear), จำนวนครั้งที่ล้าง |
| `surge.by_line[4][4]` | count | surge ต่อช่อง × level 1–4 |
| `surge.board_wear` | `OK`/`WARN`/`REPLACE_BOARD` | การสึกของ MOV บนบอร์ด (ประมาณการ ตาราง placeholder จนกว่าจะ calibrate) |
| `surge.mov[5]` | `name`, `l3`, `l4`, `wear_ppm` | MOV แต่ละตัว (R120 = ด้านเข้า) `wear_ppm` 1,000,000 = 100 % |
| `surge.blind`, `surge.enabled`, `surge.store` | bool, bool, string | ทุกช่อง OFF (มองไม่เห็น surge จาก mains) / ตัวตรวจทำงาน / ที่เก็บบน flash chip 2 (`READY` ปกติ) |
| `surge.ignored`, `surge.lost`, `surge.collapsed` | count | ไม่นับเป็น surge (CT spike ตอนไฟตก ฯลฯ) / คิวเต็ม / เกิน rate limit จึงไม่ได้บันทึกแยก (นับรวมในตัวนับแล้ว) |
| `surge.seq`, `surge.restored`, `surge.last` | number, bool, object | เลข surge event ล่าสุด / โหลดตัวนับจาก flash ตอนบูตสำเร็จ / event ล่าสุด (รูปแบบเดียวกับ `GET /api/surge`) |
| `storage.layout` | number | รูปแบบการจัดเก็บใน flash (2 ตั้งแต่ fw 0.12.2) |
| `storage.history_records`, `storage.hourly_records` | count | จำนวนข้อมูลรายนาที / รายชั่วโมงใน flash (รายชั่วโมงตั้งแต่ fw 0.12.3) |
| `storage.surge` | `state`, `event_seq`, `checkpoint_seq`, `write_errors` | ที่เก็บ surge บน flash chip 2 (`write_errors` ควรเป็น 0) |
| `storage.write_errors`, `storage.dropped` | count | เขียน flash ไม่สำเร็จ / ข้อมูลตกคิว (ควรเป็น 0 ทั้งคู่) |

| `time.valid`, `time.unix` | bool, s | บอร์ดได้เวลาจาก RPi แล้วหรือยัง, เวลาปัจจุบัน |
| `remote.*` | | สถานะ remote link ที่บอร์ดเห็น (`state`, `peer`, `connected_s`, `commands`, `rejected`, ค่าตั้ง) ไม่มี key; `remote.net` (fw ≥ 0.13.2) = ค่า `net` ล่าสุดจาก RPi (7.5) |

### 9.2 field สำหรับวินิจฉัย

`net.*` (IP, MAC, link), `relay.*` (register ของชิปรีเลย์), `power.efuse_ilim/chrg/fault/eth_rail/amc_rail/...`,
`acq.running/restarts/missed/cycles/cal`, `acq.ac[].rms_raw`, `amc_diag`, `flash[]`, `storage.*`,
`sys.heap_*`, `sys.watchdog.*`, `sys.log.*`, `sys.tasks[]`, `sys.i2c_recoveries`
ส่งต่อขึ้น NARIT ได้ทั้งหมดเพื่อให้ทีม SmartSwitch ใช้วิเคราะห์ปัญหาจากระยะไกล
รายละเอียดอยู่ใน `docs/web-status-api.md`, `docs/ac-quality.md`, `docs/phase4-power.md`

### 9.3 รูปแบบ `history`

```json
{"period_s":60,"total":1440,"offset":0,"up_now_s":86410,"unix_now":1795600000,
 "fields":["end_up_s","v_avg_x10","v_min_x10","v_max_x10","i_ma","p_dw","freq_mhz","pf_x1000","v_thd_x10","i_thd_x10"],
 "rows":[[60,2297,2281,2305,420,1032,49987,800,21,384], ...]}
```

- แต่ละแถวคือหนึ่งนาที เก่าสุดก่อน (`offset` 0 = เก่าสุด) ค่าที่ไม่มีข้อมูลเป็น `null`
- `end_up_s` = uptime ของบอร์ด (วินาที) ตอนจบนาทีนั้น แปลงเป็นเวลาจริงได้จาก `unix_now - (up_now_s - end_up_s)`
- ขอทีละไม่เกิน 120 แถว ไล่ `offset` จนครบ `total`
- **ประวัตินี้อยู่ใน RAM และเริ่มนับใหม่ทุกครั้งที่บอร์ดรีสตาร์ท** ประวัติใน flash ที่ไม่หายตอนรีสตาร์ทขอได้ทาง HTTP (9.4)
  แนะนำให้ RPi เก็บค่าจาก `status` เองเป็นหลัก แล้วใช้ `history` เติมช่วงที่การเชื่อมต่อหลุด

### 9.4 ประวัติระยะยาวใน flash ทาง HTTP (fw ≥ 0.12.3)

`GET http://<IP บอร์ด>/api/history?range=R` (port 80, ไม่ต้อง login) ตอบเป็น binary little endian (`application/octet-stream`, chunked)

| `range` | ช่วงย้อนหลัง | ขนาดช่วงเฉลี่ย (bucket) | แหล่งข้อมูล |
|---|---|---|---|
| `24h` | 24 ชม. | 60 s | flash รายนาที |
| `7d` | 7 วัน | 10 นาที | flash รายนาที |
| `30d` | 30 วัน | 30 นาที | flash รายนาที |
| `90d` | 90 วัน | 1 ชม. | flash รายนาที (เก็บได้ ~91 วัน) |
| `1y` | 366 วัน | 12 ชม. | flash รายชั่วโมง |
| `5y` | 5 × 366 วัน | 3 วัน | flash รายชั่วโมง (เก็บได้ ~7.5 ปี) |

ค่า `range` อื่นจะได้ `24h` โครงสร้าง:

| offset | ขนาด | ค่า |
|---|---|---|
| 0 | 4 | `"PQH2"` |
| 4 | u8 | version = 2 |
| 5 | u8 | จำนวน field = 9 |
| 6 | u8 | ขนาดแต่ละแถว = 22 |
| 7 | u8 | 0 |
| 8 | u16 | bucket (วินาที) 16 บิตล่าง |
| 10 | u16 | bucket 16 บิตบน (bucket = u16@8 + u16@10 × 65536; `5y` = 259200) |
| 12 | u32 | เวลาบอร์ดตอนนี้ (RTC วินาทีนับจาก 2000-01-01) |

ตามด้วยแถวละ 22 bytes เก่าสุดก่อน: u32 เวลาสิ้นสุด bucket (RTC วินาทีนับจาก 2000) แล้ว i16 × 9 ตามลำดับ
`v_avg_x10`, `v_min_x10`, `v_max_x10` (V ×10; min/max คือต่ำสุด/สูงสุดใน bucket), `i_ma`, `p_dw` (W ×10),
`f_off_mhz` (ความถี่ − 50 Hz หน่วย mHz), `pf_x1000`, `v_thd_x10`, `i_thd_x10` (% ×10) ค่า −32768 = ไม่มีข้อมูล bucket ที่ไม่มีข้อมูลเลยจะไม่ถูกส่ง

- แปลงเป็น Unix time: `unix = rtc + 946684800` ใช้ได้เมื่อบอร์ดได้เวลาจาก RPi แล้ว (`time.valid`)
  ข้อมูลที่บันทึกก่อนบอร์ดได้เวลาครั้งแรกจะมีเวลาเป็นปี 2000 (นาฬิกาบอร์ดใหม่เริ่มที่ 2000-01-01) ให้ข้ามแถวที่ `unix` < 2024 ไป
- ข้อมูลรายชั่วโมงบันทึกเมื่อชั่วโมงนั้นจบ (ช้าไม่เกิน 1 นาที) และเฉพาะเมื่อนาฬิกาบอร์ดเชื่อถือได้ ชั่วโมงที่กำลังเก็บอยู่ตอนรีสตาร์ทจะหายไป
- คำขอที่ใหญ่ที่สุด (`90d` = 2,160 แถว ≈ 47 KB) ใช้เวลาไม่กี่วินาที ไม่ควรขอถี่ เช่นขอวันละครั้งแล้วเก็บไว้ฝั่ง RPi

ตัวอย่าง Python:

```python
import struct, urllib.request
b = urllib.request.urlopen("http://192.168.0.223/api/history?range=1y", timeout=30).read()
assert b[:4] == b"PQH2"
bucket = struct.unpack_from("<H", b, 8)[0] | struct.unpack_from("<H", b, 10)[0] << 16
for off in range(16, len(b), 22):
    end_rtc, *v = struct.unpack_from("<I9h", b, off)
    unix = end_rtc + 946684800
    v = [None if x == -32768 else x for x in v]
```

ข้อมูล surge event แบบเต็มขอได้จาก `GET /api/surge?n=N&before=SEQ` (JSON, ดู `docs/web-status-api.md`)

## 10. ข้อผิดพลาดทั่วไป

```json
{"t":"error","id":"x1","error":"UNKNOWN_TYPE"}
```

| `error` | ความหมาย |
|---|---|
| `BAD_JSON` | อ่าน JSON ไม่ได้ |
| `TOO_LONG` | บรรทัดยาวเกิน 1024 bytes (บอร์ดตัดการเชื่อมต่อหลังส่ง) |
| `UNKNOWN_TYPE` | ไม่รู้จัก `t` นี้ |
| `MISSING_ID` | คำขอไม่มี `id` |
| `NOT_AUTHENTICATED` | ส่งคำขอก่อน handshake เสร็จ (บอร์ดตัดการเชื่อมต่อ) |

## 11. ตัวอย่างฝั่ง RPi (Python, สำหรับทดสอบ)

```python
import asyncio, hashlib, hmac, json, secrets, time

KEY = b"change-me-shared-key"          # ต้องตรงกับค่าที่ตั้งบนบอร์ด

def proof(label, a, b):
    return hmac.new(KEY, f"{label}:{a}:{b}".encode(), hashlib.sha256).hexdigest()

async def handle(reader, writer):
    send = lambda m: writer.write((json.dumps(m) + "\n").encode())
    hello = json.loads(await asyncio.wait_for(reader.readline(), 5))
    nb, nr = hello["nonce"], secrets.token_hex(16)
    send({"t": "auth", "nonce": nr, "proof": proof("SSW1-RPI", nb, nr)})
    ok = json.loads(await asyncio.wait_for(reader.readline(), 5))
    if ok.get("t") != "auth_ok" or not hmac.compare_digest(ok["proof"], proof("SSW1-BOARD", nr, nb)):
        writer.close(); return
    print("connected:", hello["mac"], hello["fw"])
    send({"t": "time", "id": "t0", "unix": int(time.time())})
    last_ping = time.monotonic()
    while True:
        line = await asyncio.wait_for(reader.readline(), 5)   # status ทุก 1 s
        if not line: break
        m = json.loads(line)
        if m["t"] == "status":
            d = m["data"]
            print(m["seq"], d["control"]["effective"], d["power"]["mode"])
        else:
            print(m)                                           # event, ack, result, data
        if time.monotonic() - last_ping > 10:
            send({"t": "ping", "id": f"p{int(time.time())}"}); last_ping = time.monotonic()
        await writer.drain()

async def main():
    server = await asyncio.start_server(handle, "0.0.0.0", 9001)
    async with server: await server.serve_forever()

asyncio.run(main())
```

สั่งรีเลย์ (ส่งหลัง handshake):

```python
send({"t": "relay", "id": "narit-000123", "action": "POWER_CYCLE", "channels": [2],
      "duration_s": 10, "actor": "operator:somchai", "reason": "camera hang"})
```

## 12. สิ่งที่ยังเปิดอยู่ (รอความเห็นทีม RPi)

0. ประวัติระยะยาวจาก flash ผ่าน remote link ยังไม่มี (ใช้ HTTP แทนได้ ดู 9.4) ถ้าทีม RPi ต้องการให้ส่งผ่าน port 9001 ด้วย แจ้งได้

1. status ทุก 1 วินาที (~6 KB) เพียงพอหรือมากเกินไป (ตั้งได้ 1–60 วินาที)
2. ต้องการให้ RPi ตั้งค่าบนบอร์ดจากระยะไกลด้วยหรือไม่ เช่นช่วง IP, rate limit (v0.1 ตั้งได้จากหน้าเว็บเท่านั้น)
3. update firmware ผ่าน RPi: ทำได้แล้วทาง HTTP ด้วย `tools/rpi_fota.py` (หัวข้อ 15) ถ้าต้องการให้ทำผ่าน port 9001 ด้วย แจ้งได้
4. รูปแบบ `actor` ที่ NARIT ใช้ระบุผู้สั่ง

## 13. ผลทดสอบ (firmware 0.9.0, บอร์ดที่ 2, 2026-11-26)

ใช้โปรแกรมจำลอง RPi (Python, แบบเดียวกับหัวข้อ 11) บน PC ที่ 192.168.0.222 บอร์ดอยู่ที่ 192.168.0.223
ตั้งช่วง scan .215–.225 (บอร์ดข้าม IP ของตัวเอง)

- scan เจอ RPi และ handshake ผ่านทั้งสองทาง, key ผิด → `auth_fail` แล้วบอร์ดตัด, RPi เงียบ → บอร์ดตัดที่ 30.0 วินาที
- `status` ทุก 1 วินาที (3.4 KB) `seq` ต่อเนื่อง, `time` ตั้งนาฬิกาแล้ว `unix` ตรงกับ RPi
- `get` status / waveform / fw / events (รวม `before_seq`) / history ตอบครบ, `ping` → `pong`
- ข้อผิดพลาด: channel 5 / ไม่มี `actor` → `INVALID`, ไม่มี `id` → `MISSING_ID`, JSON เสีย → `BAD_JSON`,
  `t` ไม่รู้จัก → `UNKNOWN_TYPE`, บรรทัดยาวเกิน 1024 → `TOO_LONG` แล้วบอร์ดตัดและต่อใหม่เอง
- `SET_ON` (ทดสอบเฉพาะทิศที่ไม่จ่ายไฟเข้า coil) → `ack` + `result APPLIED`, event `REMOTE_CMD` และ `RELAY` (source `REMOTE`, actor ครบ),
  ส่ง `id` ซ้ำ → ได้ `ack`/`result` เดิมโดยไม่ทำซ้ำ, คำสั่งที่สองภายใน 5 วินาที → `RATE_LIMIT`, หลัง 5 วินาที → รับ
- เชื่อมต่อต่อเนื่อง 106 วินาทีพร้อมหน้าเว็บ poll ทุกวินาที: เว็บตอบ 196/196, heap ต่ำสุด 11,376 B, stack task `remote` เหลือ 340 words

ยังไม่ได้ทดสอบ: `SET_OFF` / `POWER_CYCLE` ผ่าน remote (ต้องให้เจ้าของโปรเจคยืนยันว่าปลอดภัย), คำสั่งระหว่างโหมดปุ่ม (`LOCAL_CONTROL`),
ไฟ 24 V ดับระหว่างเชื่อมต่อ, RPi จริงหลัง router ในตู้

## 14. การเปลี่ยนแปลงตาม firmware (สำหรับทีม RPi)

`proto` = 1 ตลอด field เดิมไม่ถูกลบ โปรแกรมที่เขียนตาม 0.9.0 ยังใช้ได้ **ยกเว้นพฤติกรรมไฟดับใน 0.13.0** (ดูแถว 0.13.0)

| firmware | สิ่งที่เพิ่ม / เปลี่ยน |
|---|---|
| 0.9.0 | remote link protocol 1 (เอกสารฉบับแรก) |
| 0.11.x | `status.surge` (ตัวตรวจ surge) ข้อมูลอยู่ใน RAM |
| 0.12.0 | event `SURGE`, `SURGE_WEAR` (6.2); ตัวนับ surge เก็บใน flash ไม่หายและ**ไม่มีการ reset**; HTTP `GET /api/surge` |
| 0.12.2 | `storage.layout` = 2, `storage.surge`; ครั้งแรกที่บูตบอร์ดที่มีข้อมูลรุ่นเก่า `storage.state` อาจเป็น `MIGRATING` ไม่กี่วินาที |
| 0.12.4 | แก้ bug watchdog reset ปลอม (บอร์ด reset เองทุกไม่กี่ชั่วโมงเมื่อไม่มี jumper DIS_WDT); event `WATCHDOG`; `sys.watchdog.prev_stop` |
| 0.12.3 | `storage.hourly_records`; ประวัติรายชั่วโมง ~7.5 ปี; HTTP `GET /api/history?range=24h\|7d\|30d\|90d\|1y\|5y` (9.4) |
| 0.14.0 | channel enable (7.1b): คำสั่งใหม่ `channels`; event ใหม่ `CHANNELS`; `channels.enabled_mask` / `channels.enabled`, `control.enabled_mask`, `storage.config.ch_enabled` ใน status; ช่องที่ปิดใช้งาน `acq.ac[n].state` = `DISABLED`; `relay` บนช่องนั้นได้ `CHANNEL_DISABLED`; เปลี่ยนค่าตั้งที่ไม่ใช่ remote link ไม่ทำให้หลุดการเชื่อมต่อแล้ว ค่าเริ่มต้นทุกช่องเปิดใช้ = เหมือนเดิม |
| 0.13.2 | **ขอให้ทีม RPi ทำ:** ส่ง `net` (7.5) หลัง handshake / เมื่อสถานะเปลี่ยน และตอบ `net_query` (6.4) เพื่อให้จอ OLED บอกช่างว่าตู้ออกเน็ตได้ (ถ้ายังไม่ทำ จอขึ้น `NET ?` และบอร์ดไม่ส่ง `net_query`); event ใหม่ `SURGE_CLEAR` (`board_wear_before`, `worst_ppm_before`, `surges_before`, `surge_seq`): ตัวนับ surge ถูกล้างทาง serial ที่บอร์ด (ทำในโรงงาน); `SURGE.kind` ใหม่ `mains_edge`, `meas_fault` (ไม่นับ wear); `surge.mains_edge`, `surge.meas_fault`, `surge.clears`; `amc_diag` เป็นค่าหลัง debounce และมี `amc_diag_raw`, `amc_diag_glitch`, `amc_diag_edges`; กระแส CT ต่ำกว่า 25 mA แสดงเป็น 0 และไม่สะสมพลังงาน (ก่อนหน้านี้ไม่มีโหลดก็นับ ~2.5 W) |
| 0.13.1 | DHCP ไม่หยุดลองอีกแล้ว: ถ้าไม่ได้ IP ใน 10 s บอร์ดใช้ 192.168.0.223 ชั่วคราวแต่ยังขอ DHCP ต่อ พอ 4G router พร้อม (บูตช้ากว่าบอร์ด หรือหลังไฟดับแล้วกลับ) บอร์ดได้ IP วงของตู้เองโดยไม่ต้องรีเซ็ต ก่อน 0.13.1 ค้างที่ .223 จนรีเซ็ต และคุยกับ Pi ไม่ได้; ไม่มี field เปลี่ยน |
| 0.13.0 | **เปลี่ยนพฤติกรรม:** จำสถานะรีเลย์ข้ามไฟดับ (8.3) ไม่ต้องสั่ง `SET_OFF` ซ้ำหลังไฟกลับ; `SET_OFF` ตอนไม่มี 24 V ถูกยอมรับ; event `RULE_C` = power-cycle ถูกจบเพราะไฟ 24 V หาย; event ใหม่ `RELAY_RESTORE`; `control.commanded`, `control.retain_note` |

สิ่งที่ฝั่ง RPi ควรทำ:
- รับ event `SURGE` / `SURGE_WEAR` แล้วส่งต่อ NARIT โดยเฉพาะ `SURGE_WEAR` ระดับ `REPLACE_BOARD` = แจ้งเปลี่ยนบอร์ด
  (ค่าการสึกของ MOV ยังเป็นค่าประมาณจนกว่าจะ calibrate จากข้อมูลจริง ให้ดูเป็นแนวโน้ม)
- event `type` ที่ไม่รู้จักให้เก็บหรือข้าม อย่าถือเป็น error
- ถ้าต้องการกราฟย้อนหลังยาว ขอ `GET /api/history?range=...` ไม่บ่อย (เช่นวันละครั้ง)

## 15. อัปเดต firmware (FOTA) จาก RPi

RPi อัปเดต firmware ของบอร์ดได้ผ่าน **HTTP ของบอร์ด (port 80) ใน LAN ตู้** ไม่ได้ผ่าน remote link (port 9001)
ใช้สคริปต์ `tools/rpi_fota.py` ใน repo นี้ (Python 3 ไม่ต้องติดตั้ง library เพิ่ม)

### 15.1 สิ่งที่ต้องมี

- ไฟล์ firmware `.ssw` ที่ทีม SmartSwitch ส่งให้ (ตั้งชื่อตามเวอร์ชัน เช่น `smartswitch-0.12.4.ssw`)
- รหัสผ่านเว็บของบอร์ด (ทีม SmartSwitch ให้แยกต่างหาก)
- **ทั้งไฟล์ `.ssw` และรหัสผ่านเป็นความลับ** (ในไฟล์ `.ssw` มีรหัสผ่านอยู่ด้วย):
  เก็บบน RPi ให้อ่านได้เฉพาะ user ที่รันสคริปต์ (`chmod 600`) ส่งจาก NARIT มา RPi ผ่านช่องทางที่เข้ารหัส (VPN / scp) เท่านั้น
  อย่าเก็บใน log, git หรือที่เปิดสาธารณะ

### 15.2 วิธีใช้

```bash
# รหัสผ่านอยู่ในไฟล์ (บรรทัดแรก) หรือใน environment variable SMARTSWITCH_WEB_PASSWORD
chmod 600 /etc/smartswitch/web_password
python3 rpi_fota.py smartswitch-0.12.4.ssw --ip 192.168.0.223         --password-file /etc/smartswitch/web_password --expect 0.12.4
```

| ตัวเลือก | ความหมาย |
|---|---|
| `--ip` | IP ของบอร์ด (RPi รู้จาก `peer` ของการเชื่อมต่อ remote link) |
| `--expect X.Y.Z` | **แนะนำให้ใส่เสมอ** ถ้าไฟล์ที่อัปโหลดไม่ใช่เวอร์ชันนี้จะไม่ติดตั้ง |
| `--upload-only` | อัปโหลดและให้บอร์ดตรวจไฟล์ แต่ยังไม่ติดตั้ง (ใช้ซ้อมได้ ไม่ reboot) |
| `--timeout` | เวลารอผลหลังสั่งติดตั้ง (ค่าเริ่มต้น 300 วินาที) |

ผลลัพธ์ (exit code): `0` = สำเร็จ (`COMMITTED`), `2` = firmware ใหม่ไม่ผ่าน บอร์ดกลับไปใช้ตัวเดิมเอง, `3` = บอร์ดไม่รับไฟล์ (ไฟล์เสีย / เวอร์ชันไม่ตรง), `1` = อื่นๆ (ติดต่อบอร์ดไม่ได้, รหัสผ่านผิด, บอร์ดกำลังอัปเดตอยู่)
สคริปต์ไม่พิมพ์รหัสผ่านออกมา

### 15.3 สิ่งที่เกิดขึ้นบนบอร์ด

1. สคริปต์ตรวจว่าบอร์ดว่าง (ไม่ได้อยู่ระหว่างอัปเดตครั้งก่อน) แล้ว login
2. อัปโหลด (~290 KB, ~6 วินาทีใน LAN) บอร์ดเขียนลง flash สำรองและตรวจ SHA-256 **firmware ที่รันอยู่ยังไม่เปลี่ยน**
3. สั่งติดตั้ง บอร์ด reboot และ bootloader ติดตั้ง (~30 วินาที) ระหว่างนี้ remote link หลุด แล้วบอร์ดต่อกลับมาเอง
4. firmware ใหม่ทำงานแบบทดลอง (trial) ถ้าทำงานปกติ 60 วินาทีจะยืนยันตัวเอง → `COMMITTED`
   ถ้า reset ซ้ำ 3 ครั้งโดยไม่ยืนยัน bootloader จะคืน firmware เดิมให้เอง → `ROLLED_BACK`
5. RPi จะได้ event `FIRMWARE` (หัวข้อ 6.2) บอกผลด้วย ส่งต่อให้ NARIT ได้

ใช้เวลารวมประมาณ 1.5 นาที (ทดสอบกับบอร์ดจริง 2026-12-07: อัปโหลด 6 s, offline 27 s, ยืนยันหลังบูต 60 s → `COMMITTED`)

### 15.4 ข้อควรระวัง

- **รีเลย์ไม่เปลี่ยนสถานะระหว่างอัปเดต** (bootloader ไม่แตะรีเลย์) โหลดที่เปิดอยู่ยังเปิดอยู่ แต่ระหว่าง ~30 วินาทีนั้นบอร์ดรับคำสั่งรีเลย์ไม่ได้
  และไม่มีการวัดค่า/ตรวจ surge ควรอัปเดตในช่วงที่ไม่ต้องสั่งงานโหลด
- อย่าตัดไฟบอร์ดระหว่างอัปเดตถ้าเลี่ยงได้ (ทดสอบแล้วว่าไฟดับระหว่างติดตั้งบอร์ดจะติดตั้งต่อเองเมื่อไฟมา แต่ไม่ควรทำโดยตั้งใจ)
- รหัสผ่านผิดหลายครั้ง บอร์ดจะล็อกการ login ชั่วคราว (HTTP 429) รอแล้วลองใหม่ อย่าวนลองอัตโนมัติ
- อัปเดตทีละบอร์ด และรอผลครั้งก่อนให้เสร็จก่อน
- **ห้ามติดตั้ง firmware ต่ำกว่า 0.12.2** บนบอร์ดที่รัน 0.12.2 ขึ้นไป (ข้อมูลใน flash จะอ่านไม่ได้) ใช้ `--expect` และใช้เฉพาะไฟล์ที่ทีม SmartSwitch ส่งให้
- อย่าเปิด port 80 ของบอร์ดออกนอกตู้ ให้ RPi เป็นตัวกลางเท่านั้น
