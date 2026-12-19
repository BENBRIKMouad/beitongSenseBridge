# BEITONG (Betop) KP70 / KP70 6D vendor HID protocol

Task T1.1 of `docs/PLAN.md`. Source: the per-model JS in Betop's Electron app
(`betopgame/uQPyfSxx/resources/app/20261125.asar`), extracted to `re/betop-asar-js/`
(git-ignored). Shared helpers come from `joyconn.js` and `profile_helper.js`. UI call sites come from
`third/gen4/static/js/app.b810d600.js`. The native `JoypadConnHelper` that actually touches HID
is out of scope here (that is T1.2), so every claim about the wire below the JS layer is marked
**inferred**.

Confidence labels:
- **confirmed**: read directly in the JS.
- **inferred**: follows from the JS but depends on native behaviour or naming.
- **unknown**: the JS doesn't say. These are listed in [Open questions](#7-open-questions-for-the-hardware-probe-t13).

Golden vectors: `tests/data/betop_golden.json`.

---

## 0. Read this first: opcode notation in PLAN.md is mixed

The command byte is `op | (sub << 4)`: the low nibble is the command group and the high nibble is
the sub-command. `kp70.js:1474` dispatches replies with `cmd = header & 0xf`, and every request
builder writes `chartoHex(op | (sub << 4))`. **Every opcode in this document is the wire byte.**

`docs/PLAN.md` §1 and the T1.1 brief mix two notations:

| PLAN says | Function | Real wire byte | Consequence |
|---|---|---|---|
| `0x16` | setVibrate | `0x16` | same |
| `0x36` | setFuncReset | `0x36` | same |
| `0x51` | getBaseInfo | **`0x15`** | PLAN wrote `op,sub` |
| `0x52` | getKeyEvent | **`0x25`** | |
| `0x53` / `0x54` | getTestData / Ext | **`0x35` / `0x45`** | |
| `0x55` | getFWInfo | `0x55` | same by coincidence |
| `0x13` "exit mode" | exitMode | **`0x31`** | |
| `0x81` | getRemoteInfo | **`0x18`** | |
| `0x31` "save" (forbidden) | saveAppConfig | **`0x13`** | **a deny-list of `0x31` blocks exitMode and lets the flash save `0x13` through** |
| `0x32` "reload" (forbidden) | reloadAppConfig | **`0x23`** | |
| `0x33` "restore fw" (forbidden) | setRestoreFW | `0x33` | same |
| `0x27` / `0x37` "MAC" (forbidden) | get/setMac, get/setTargetMac | `0x27` / `0x37` | these are already wire bytes |
| `0x17` test mode | enterTestMode | `0x17` | same |

**T3.1 must deny the wire bytes `0x13 0x23 0x33 0x27 0x37`, and also the profile writes
`0x22 0x62 0xA2 0xE2` (§2).** It must not deny `0x31`. Sources: `kp70.js:2055-2102`,
`kp70.js:2488-2493`, `kp70.js:2169-2237`. Confirmed.

---

## 1. Framing

### 1.1 Request

```
byte 0      report ID = 0x02                          (CONFIG_REPORT_ID, kp70.js:6, kp70c.js:7)
byte 1      command  = op | (sub << 4)                 (op 2 also packs a 2-bit type in bits 6..7)
byte 2..n   payload, command-specific
rest        padding up to the HID report length
```

| Item | Value | Confidence | Evidence |
|---|---|---|---|
| Report ID | `0x02`, sent as the first byte of the hex string | confirmed | `kp70.js:6`; each builder starts with `chartoHex(CONFIG_REPORT_ID)`, e.g. `kp70.js:1916` |
| Report length | 64 bytes | inferred | `RegisterDev2(0x20bc, PID, 0xff, 0x3, -1, 64, …)` at `kp70.js:3800-3813` and `kp70c.js:4219-4232`. The 6th argument is 24 or 64 across other Betop models, which fits a report-length parameter |
| Padding | `0x00` | inferred | The JS sends only the meaningful bytes (2 to 14). The native layer must pad. kp70c's explicit 8 zero bytes in `_setVibrate` (`kp70c.js:2380-2381`) suggest zero padding |
| Does the 64 include the report ID? | unknown | unknown | Probe: read `OutputReportByteLength` |
| Checksum, CRC, sequence | **none** on normal commands | confirmed | No builder appends one. `joyconn.js:184-229` `sendCmd` would prefix a u16 request ID, but kp70/kp70c never call `sendCmd` (0 occurrences). CRC16 (native `CalcCrc16`) appears only in `setMac1` and `setTargetMac` (`kp70.js:2208-2237`), which are forbidden. Profile writes are acknowledged with a 16-bit additive sum (`profile_helper.js:177-186`, `kp70.js:1798-1817`) |
| Encryption | off | confirmed | `SetHidWriteEnc 0x0`, `kp70.js:3817` |
| Write pacing | ≥16 ms between HID writes, enforced natively | inferred | `SetHidWriteDelay 16`, `kp70.js:3816`, `kp70c.js:4235`. The name and value suggest a minimum inter-write gap, so at most about 62 writes/s across **all** commands |
| Endianness | little-endian | confirmed | `PROT_BE = 0` (`kp70.js:4`). `hextoShort`, `shorttoHex` and `hextoInt` swap bytes when `PROT_BE` is 0 (`joyconn.js:5-27,44-49`) |

**JS helpers** (`joyconn.js:1-27`):
- `chartoHex(v)`: `("0" + parseInt(v).toString(16).toUpperCase()).substr(-2)`, two uppercase hex
  digits. Values above 255 keep only the last two digits (that is, `v & 0xFF` for positive ints).
  Negative values produce garbage such as `"-1"`, which is why `exitMode` must never be sent
  before a ping reply has filled the defaults.
- `hextoChar(s)`: `parseInt(s, 16)`.
- `hextoShort(s)`: u16 LE from 4 hex chars. Given 2 hex chars it returns that byte (`kp70c.js:1887-1889` relies on this).
- `n_to_sign(v, 16)`: u16 to int16.

**Path through the app** (confirmed, `kp70.js:1903-1907`, `1338-1348`):
`sendPack(devid, name, hex)` drops the packet if `appset.connstatus[devid] != "1"`. Otherwise it calls
`writecb(devid, name, hex)`, which calls `betoplib.Invoke("JoypadConnHelper", "SendData", devid, hex)`.
`name` is only used for logging. Ping and empty names are not logged.

### 1.2 Reply

Replies are input reports read from the same device. In the JS each reply is a hex string whose
first byte is the report ID:

```
byte 0   report ID (0x02, inferred: same as requests)
byte 1   header: echoes the request command byte
byte 2.. payload
```

Evidence: the parser takes `header = hextoChar(data.substr(2, 2))`, i.e. byte 1 (`kp70.js:1473`),
and reads payload from hex offset 4 = byte 2. On the non-PC channel the app prepends
`chartoHex(CONFIG_REPORT_ID)` to the received data (`kp70.js:1271-1273`) so that the layout matches. Confirmed for the
JS layout. Whether the PC native layer filters on report ID is inferred.

### 1.3 Wired vs dongle, and the channel constants

| Constant | Value on PC | Meaning | Evidence |
|---|---|---|---|
| `CONFIG_CHANNEL` | `1` | Build flavour: 1 = PC app with native HID. 2 and 3 = a hosted/mobile flavour that relays through `pcHandleSendData("7312", …)` with a 16 ms send queue | `kp70.js:5`, `1250-1336`, `3875` |
| `CONFIG_APP_CHANNEL` | `1` (2 on other flavours) | Sent in the high nibble of ping/syncMode byte 3. The pad echoes it back as `app_channel` | `kp70.js:10-12`, `2045-2050`, `1484` |
| `"7312"` | n/a | Default target ID for `pcHandleSendData` on channel 2/3 only. **Not used on PC** | `kp70.js:1304-1309` |
| `pingtimeout` | 500 ms (1000 ms on channel ≠ 1) | | `kp70.js:1350-1353` |

**Wired and dongle use the same protocol.** Confirmed in the JS:
- The pad PID is registered as the main device and the dongle PID as an "alternate" device in the
  same slot: `RegisterDev2(VID, JOYPAD_PID, …)` and `RegisterAlterDev(VID, DONGLE_PID, …, 0)`
  (`kp70.js:3809-3811`). Both are `devid 0`, and every runtime command goes to `devid 0`.
- `checkDongle()` only checks whether `GetDevInfo(0)` contains the dongle PID. It then sets
  `appset.dongle_mode` and picks the firmware image (`kp70.js:2733-2756`). No opcodes change.
- KP70C only: in dongle mode the app also sends `getRemoteInfo` (`0x18`) before `getFWInfo`
  (`kp70c.js:2879-2884`) and waits for the far-end firmware version before treating the session as
  up (`kp70c.js:1795-1807`).
- `0x55` byte 5 (`fw_conn`) dropping to 0 makes the app reset its session (`kp70.js:2806-2813`).
  So `fw_conn` is probably the pad↔dongle link flag (inferred).
- `devid 1` exists only in factory test builds, where the pad and dongle are registered as two separate devices
  (`kp70.js:3798-3803`).
- VID `0x20DD` with the dongle PID is registered only when forcing a firmware update or in test
  builds (`kp70.js:3802`, `3812-3813`), so it is likely the bootloader/DFU identity. **Never open it.**

### 1.4 HID interface / usage

`RegisterDev2(vid, pid, 0xff, 0x3, -1, 64, …)` (`kp70.js:3809`). Across all Betop models the third
argument takes values `0xff00`, `0xff80`, `0xff7a`, `0xffff` and `0xff`, and the fourth takes
`1`/`2`/`3`. That pattern looks like **usage page, usage**. `-1` is probably "any interface number"
and 64 is the report length. The vendor collection is therefore likely
**Usage Page `0x00FF`** (a one-byte `05 FF` descriptor item), **Usage `0x03`**, with 64-byte reports.
Confidence: inferred. T1.2/T1.3 must confirm it from the descriptor.

---

## 2. Commands

"Safe?": **safe** = read-only or volatile output, fine for the bridge. **caution** = changes runtime
state, not needed in v1. **NEVER** = flash, pairing or config write.

| Wire | op/sub | Function | Request bytes (after zero padding) | Reply header and layout | Safe? | Evidence |
|---|---|---|---|---|---|---|
| `0x11` | 1/1 | `syncMode(1, mid, pid)` | `02 11 mid (pid&0xF)\|(APP_CH<<4)` | `0x11`, same as ping reply | caution (switches active mode/profile) | `kp70.js:2040-2047` |
| `0x21` | 1/2 | **Ping** `syncMode(2)` | `02 21 00 10` | `0x21`: b2 = curMode \| defMode<<4, b3 = curProfile \| appChannel<<4, b4 = defProfileXInput \| defProfileNS<<4 | **safe** | `kp70.js:2048-2051`, `1475-1520` |
| `0x31` | 1/3 | `exitMode` | `02 31 defMode defProfile` (defProfile = XInput default if defMode==0, else NS default) | none parsed | **safe** (restores default mode on app exit) | `kp70.js:2055-2064`, `3757-3773` |
| `0x12` | 2/1, type 0 | `getFlashProfile(id, adr, len)` | `02 12 id adrLo (adrHi&3)\|(lenU<<2)` | `0x12`: b2 = id, b3-4 = pos, data from b5 | safe (read). App only calls it from dead code | `kp70.js:2029-2038`, `1740-1746`, `2672-2681` |
| `0x52` / `0x92` / `0xD2` | 2/1, type 1/2/3 | `getProfileData(type, adr, len)`: profile / global / macro | `02 (0x12\|type<<6) adrU&0xFF ((adrU>>8)&3)\|(lenU<<2)`, where adrU = adr/16 and lenU = ceil(len/16) | echoed header; b2-3 = pos (LE u16: adr=(pos&0x3FF)*16, len=(pos>>10)*16); data from b4 | safe (read) | `kp70.js:1929-1937`, `1662-1739` |
| `0x22` / `0x62` / `0xA2` / `0xE2` | 2/2, type 0–3 | `setProfileData` | `02 hdr adr len data…` (up to 48 data bytes per packet) | echoed; b2-3 pos, b4-5 = u16 additive checksum of what the pad stored | **NEVER** (writes live config; the app follows with `0x13` save) | `kp70.js:1950-1962`, `1772-1817`, `2664-2669` |
| `0x13` | 3/1 | `saveAppConfig` | `02 13` | `0x13`: b2 = result, 0 = ok | **NEVER** (flash) | `kp70.js:2085-2102` |
| `0x23` | 3/2 | `reloadAppConfig` | `02 23` | `0x23`: b2 = result, 0 = ok | **NEVER** | `kp70.js:2066-2083` |
| `0x33` | 3/3 | `setRestoreFW` | `02 33` | none | **NEVER** | `kp70.js:2488-2493` |
| `0x15` | 5/1 | `getBaseInfo` | `02 15` | §4.1 | **safe** | `kp70.js:1915-1919`, `1525-1541` |
| `0x25` | 5/2 | `getKeyEvent` | `02 25` | §4.2 | **safe** | `kp70.js:1921-1927`, `1551-1610` |
| `0x35` | 5/3 | `getTestData` | `02 35` | §4.3 (needs test mode) | caution | `kp70.js:2468-2476`, `1612-1626` |
| `0x45` | 5/4 | `getTestDataExt` | `02 45` | §4.3 (needs test mode) | caution, never used by the app | `kp70.js:2478-2486`, `1627-1660` |
| `0x55` | 5/5 | `getFWInfo` | `02 55` | `0x55`: b2 fwver, b3 minor, b4 local, b5 `fw_conn` | **safe** | `kp70.js:2461-2466`, `1543-1550` |
| `0x16` | 6/1 | `_setVibrate(l, r, lt, rt)` | KP70: `02 16 l r lt rt`. KP70C: `02 16 l r lt rt` + 8×`00` | none | **safe** | `kp70.js:2107-2116`, `kp70c.js:2373-2384` |
| `0x36` | 6/3 | `setFuncReset` | `02 36` | none | caution (meaning unclear, §3.4) | `kp70.js:2129-2134` |
| `0x17` | 7/1 | `enterTestMode` | `02 17 01` | `0x17` (any payload) = ack | caution (factory, no exit command found) | `kp70.js:2282-2288`, `1820-1827` |
| `0x27` | 7/2 | `getMac` (6 zero bytes) / `setMac` (6 MAC bytes) / `setMac1` (+CRC16) | `02 27 …` | `0x27`: b2..b7 MAC, reversed | **NEVER** (read and write share one opcode) | `kp70.js:2169-2225`, `1828-1835` |
| `0x37` | 7/3 | `getTargetMac` / `setTargetMac` | `02 37 …` | `0x37`: b2..b7 peer MAC | **NEVER** | `kp70.js:2182-2237`, `1836-1841` |
| `0x18` | 8/1 | `getRemoteInfo` (KP70C) | `02 18` | `0x18`: b2 fwver, b3 minor, b4 local (far end) | **safe** | `kp70c.js:2737-2742`, `1759-1767` |

The brief also mentions a `0x41` / `0x14` command. No `op 4` builder exists in kp70/kp70c except dead
test code `test2()`. That code wraps `0x14 01 00 00 00 03` in a `uartPack` frame (`7E 00 0000 len … CRC16 E7`)
for a **devid 2 "screen"** device (`kp70.js:2495-2505`, `3921-3936`). It is a template leftover with no
caller and should be ignored. Confirmed. The live `0x14` is the
firmware updater's bootloader-entry command (§2b).

### 2b. Commands outside `kp70*.js` (checked 2026-11-28)

`re/tools/opcode_coverage.py` lists every command byte built in `kp70*.js` and every `02 xx` packet
that Betop's native binaries store, then fails when a byte has no row in a section-2 table. Its
sources: newAIPan and aipan70 (with their `BetopGameSDK.dll`), `BetopJoyCommon*.dll`,
`BetopFirmwareExt.exe`, the Electron addon `20261125.node` (betoplib) and, since 2026-12-19, the downloaded
helper `btGameCenterDet.exe` (the scanner also reads 8-byte stores now, which is how `0x76` was found). These bytes come only
from the native code. All five were read by static disassembly. **confirmed** unless marked.

| Wire | op/sub | Function | Request bytes | Reply | Safe? | Evidence |
|---|---|---|---|---|---|---|
| `0x56` | 6/5 | **Live trigger effect** (T1.4.5; None, Race, Gun, Shot and Follow **confirmed on hardware** 2026-12-19, T1.4.6): `02 56 side type params… damp1 damp2`, side 0 left / 1 right, type 0 None, 1 Race, 2 Gun, 3 Shot, 4 Follow, 5 Multiple. Expires after a few seconds unless re-sent; not kept across power-off. The overlays only send `02 56 side 00` (type None, clears that trigger); `btGameCenterDet.exe` sends every type | `02 56 01 01 start strength 00 00` (right, Race), `02 56 side 00` (None); full layouts in T1.4.5 | none seen | probe only: None, Race, Gun, Shot, Follow; strength ≤ 70, Betop's config ranges otherwise, trailing bytes 0 (Follow's flag 0/1); never Multiple | newAIPan `0x14004aa30` (`cmp al,1` at `0x14004ab0f`); aipan70 `0x408424`, `0x408500`; btGameCenterDet `0x1401dccc0` |
| `0x86` | 6/8 | Macro record on the pad. `k` = `0x10`–`0x15` starts recording on M1–M6, `0xFF` stops. The sender rejects any other `k` | `02 86 k` | not traced | **NEVER** (records into the pad's macro memory) | newAIPan `0x140037490`: range check `k-0x10 ≤ 5 or k == 0xFF`, log `[MACRO_RECORD] rejected invalid command keyCode`; the stop caller at `0x1400fc192` passes `0xFF` after `stop request accepted` |
| `0x14` | 4/1 | Firmware update: ask the pad to reboot into its bootloader. Resent every 1000 ms until a VID `0x20DD` device appears | `02 14 01 00 00 00 0N`, N = 1, 2, 3 | none (the pad re-enumerates) | **NEVER** | betoplib update types 15 and 17–20 reach it. KP70/KP70C pad = type 19, KP70C dongle = type 20 (`SetUpdateInfo(0, 19, "KP70C_gamepad.bin")`, `kp70c.js:3027-3037`). Builder `0x1008330c`; `cmp esi,0x20dd` at `0x10083360` |
| `0x34` | 4/3 | Firmware update: image verification. The updater first hashes the image with SHA-256 (IV constants at `0x10081656`) | `02 34 n s`, s = 0, 1, 2 | checks `02 34 n 00`; later bytes not decoded | **NEVER** | betoplib `0x10082443`–`0x1008246d` (types 17–20), `0x10081748` (types 15/16) |
| `0x85` | 5/8 | **PG01A only** (Betop's steering-wheel pad, PIDs `0x5161`/`0x5196`, `pgv1.js:17-21`): steering-angle poll for the "steering HUD", every 1000 ms while `enable_steering_hud` is on | `02 85` | `02 85`; b2–3 = u16 (stored raw); b4–5 = s16, × 180 / 32767 = degrees | not a KP70 command: never sent to KP70/KP70C | newAIPan `PG01ADevice` vtable slot 11 → `0x1400b6c70`; reply parse at `0x1400b8e43`; floats 180.0 at `0x1401909a4`, 32767.0 at `0x140190a00` |
| `0x76` | 6/7 | **Motor effects, sub-command in byte 2** (only `btGameCenterDet.exe`, found 2026-12-19). **`01` = shoulder (LB/RB) motors:** `02 76 01 side` + 13 bytes (`SendShoulderEffect(orientation, 13 bytes)`, 17-byte packet; the `[SHOULDER]` log prints these 14 values), or `02 76 01 side step s1 t1 … s10 t10` (21 bytes = an `effect.json` shoulder `Vibration` entry: step count, then strength 0–255 / time pairs; 25-byte packet). **`02`–`05` = trigger presets:** `02 76 mode side` + 31 bytes (35-byte packet, sender `0x1401de000`), a step count then 3-byte steps, from named presets (无 None, 重卡车 Heavy Truck, 方程式卡丁车 Formula Kart, 跑车 Sports Car, 弓箭 Bow, 重剑 Greatsword, 拳 Fist, 棍棒 Club, 机枪 Machine Gun, 蓄能枪 Charge Gun, 手枪 Pistol, 狙击 Sniper); sent on LT/RT pulls. Side 0/1, anything else is not sent | see Function | none seen | sub `01` 21-byte form: probe only (**hardware 2026-12-19:** `02 76 01 side 01 A0 14` gives LB/RB press feedback, see T1.4.6); presets: probe only, Betop's 12 bodies byte for byte in modes 2 and 4 (the only modes Betop sends: 2 mostly with 无 on both sides as a reset, 4 with active presets), table below; everything else not allowed | sub `01`: builders `0x1401dcac0` (14 B), `0x1401ddc20` (21 B), `0x1401dd730`, `0x1401ddab0`; near `LeftFollowShoulder`/`RightFollowShoulder` and the `vibration1Strength`… parser. Presets: `0x1401de880` → sender `0x1401de000` (side check at `0x1401de7d8`), `0x1401dec20`; near `LT-rising-edge`, `LT-follow`. *Confirmed:* layouts. *Inferred:* shoulder vs trigger, from the strings |
| `0x96` | 6/9 | 10-byte packet `02 96` + 8 bytes copied from a struct. The builder has no direct callers (unused, or reached through a pointer) | `02 96 b0…b7` | not traced | **never** (unknown) | `btGameCenterDet` `0x1401dde70` |
| `0x3F` | 15/3 | 4-byte packets `02 3F 00 00` and `02 3F 0B 00`, built six times in one function. Meaning unknown | `02 3F n 00` | not traced | **never** (unknown) | `btGameCenterDet` `0x1402882ac`–`0x140288713` |
| `0xAF` `0xE7` `0xFF` | — | **Not commands** (scanner false positives in `btGameCenterDet`): a table of hash constants (`0x1402fd166`), data bytes `27 02 E7 10 10` (`0x140289d56`), an unrelated byte store and a misaligned decode (`0x1401fd428`, `0x14023e6f0`) | — | — | — | checked by disassembly 2026-12-19 |

**Who sends what in newAIPan (the KP70C overlay).** newAIPan has one class per model (`KP70Device`,
`KP70CDevice`, `KP70C1Device`–`KP70C4Device`, `KP70A1Device`, `PG01ADevice`, KP20/KP40/KP50 classes),
all built on a shared `HIDDevice` base. `re/tools/class_opcodes.py` walks each class's virtual
methods and their direct calls three levels deep. From `KP70CDevice`, the only command reached is
`0x16`, through two base-class methods:
- slot 23 (`0x140037770`): `Sleep(300)`, then `02 16 L R 00 00` with each grip at `0x00` or `0xFF`;
- slot 24 (`0x140037ac0`): `02 16 00 00 00 00` (stop).

Betop's own apps never send trigger-motor values (bytes 4–5) or KP70C bytes 6–13. Ping, the key and
battery polls, `0x56` and the CfgSync writes (`0x62`, `0x13`) run on worker threads that a
direct-call walk doesn't reach. They are attributed by address in A.2 and T1.4.

**Deny-list fix.** `0x34` was not on the deny-lists, although A.3 item 4's "low nibble `0x4`" rule
covers it. It is now forbidden in `kForbiddenOpcodes`, `forbidden_opcodes` and the probe.

### Reply dispatch

Confirmed, `kp70.js:1469-1878`, `kp70c.js:1705-2160`. `datacb(devid, hex)` calls `_datacb`, which
switches on `header & 0xF`:
- `1`: sub 1/2, sync/ping reply
- `2`: profile read/write. Here `sub = (h>>4)&3` and `type = (h>>6)&3`
- `5`: sub 1 base info, 2 key event, 3 test data, 4 test data ext, 5 FW info
- `7`: sub 1 test-mode ack, 2 MAC, 3 peer MAC
- `8` (KP70C only): sub 1 remote FW info

Then any one-shot callbacks registered with `registerDataCB` are called (`kp70.js:1880-1901`). These are used
by save and reload. There are no request IDs, so a reply is matched only by its header byte. The
native `RecvData` returns a JSON array of hex strings, which `parseResponse1` drains every 10 ms
(`kp70.js:2829-2837`, `3835-3843`).

---

## 3. Session lifecycle

### 3.1 What the PC app does

Confirmed unless marked.

1. **Init** (`kp70.js:3782-3888`): `SetDevCfgName`, register devices, `SetHidWriteDelay 16`,
   `SetHidWriteEnc 0`, `InitThreads`. Then start these timers:
   - `syncConn` every 200 ms: polls `GetDevStatus`, increments `conntimeout` by 200 ms while connected (`kp70.js:2758-2827`)
   - `_syncConfig` every 500 ms (`kp70.js:2696-2702`)
   - read pump every 10 ms, which also calls `parseResponseTimeout()` and so drives the **ping** (`joyconn.js:253-268`)
   - `syncConfigTimer` every 500 ms: **`getBaseInfo` (0x15) every 500 ms** (`kp70.js:2568-2587`, `3844-3846`)
   - `syncConfigCycle` every 60 ms: vibration flush (`kp70.js:2544-2566`)
   - vibration refresh every 4000 ms (`kp70.js:3865-3871`)
   - `getKeyEvent` (0x25) every **250 ms** on PC (`kp70.js:3880-3883`), every 25 ms on channel 2/3
2. **On connect**: `syncConn` sees `connstatus "1"`, then calls `resetConn`, `checkDongle()` and `syncConfig()`
   (`kp70.js:2767-2778`). `_syncConfig` then sends, one step per 500 ms tick:
   1. `getFWInfo` (0x55) until it gets a reply (`kp70.js:2602-2607`). On KP70C dongle, `getRemoteInfo` (0x18) + 0x55 first (`kp70c.js:2879-2884`).
   2. Ping (0x21) until the reply sets `presyncinit` (`kp70.js:2624-2629`, `1491-1500`).
   3. `syncMode(1, mode, profile)` (0x11) echoing the pad's current mode/profile, until the reply matches (`kp70.js:2631-2635`, `1505-1508`).
   4. `getBaseInfo` and profile reads (0x52…). After user edits the app also sends profile writes (0x62) and **autosaves (0x13) 1 s after a change** (`kp70.js:2637-2669`).
3. **Steady state**:
   - Ping `02 21 00 10` every **500 ms**. The ping is skipped until `syncinit` is set and while test mode is on
     (`kp70.js:1354-1363`). The JS `sendPack` path never updates `lastpingtime`, so the ping is a fixed
     500 ms timer that isn't reset by other traffic (`joyconn.js:262-267`).
   - `0x15` every 500 ms and `0x25` every 250 ms.
   - Every write is gated on `conntimeout ≥ 600 ms` after connect (`kp70.js:2553`, `2577`).
   - A ping reply whose mode, profile or `app_channel` differs from what the app expects resets the
     sync. This is how the app notices the user changing profile on the pad (`kp70.js:1510-1515`).
4. **On exit** (`window.custom_app_exit`, `kp70.js:3757-3773`, `kp70c.js:4176-4192`): if synced, the app
   saves pending edits (`0x13`, which the bridge must not do). Then it sends **`exitMode` (0x31) 6 times, 100 ms
   apart**, and destroys the app. It sends **no `setVibrate(0,0,0,0)` and no `setFuncReset`** on exit.
   UI pages call `setVibrate(0,0,0,0)` when they are destroyed (`app.b810d600.js`, `destroyed:` handlers).

### 3.2 Minimum for the bridge (recommended, inferred)

- Open the vendor collection. Wait at least 600 ms after open, as the app does.
- Optional but recommended: send `0x55` once and `0x21` once, which gives the mode/default
  profile for a later `exitMode`. Then ping every 500 ms. The app sends 0x16 without waiting for sync,
  since `syncConfigCycle` only checks `connstatus` and `conntimeout` (`kp70.js:2544-2558`). So
  vibration is not documented to need the ping handshake (inferred).
- Poll `0x15` at 1–2 Hz for battery.
- On exit, Ctrl+C or the watchdog: send `02 16 00 00 00 00` twice, then `exitMode` only if a ping reply was seen.
- Never send `0x11`, the op-2 writes, `0x13`, `0x23`, `0x33`, `0x27`, `0x37`, or `0x17`.

### 3.3 Vibration flush and rate

- `setVibrate(l, r, lt, rt)` only stores `last_vib` and sets `vib_change = 2` (`kp70.js:2118-2127`).
- `syncConfigCycle` (every **60 ms**) sends `_setVibrate(last_vib…)` and decrements `vib_change`. So each
  change goes out **twice, 60 ms apart**, always with the newest values (`kp70.js:2555-2558`).
- Every **4000 ms**, if any motor is non-zero and nothing is pending, it re-sends once (`kp70.js:3865-3871`).
  That reads like a guard against lost packets or a firmware motor timeout longer than 4 s (unknown, so probe it).
- **App rate: ≤16.7 Hz** for vibration. The native write gap of 16 ms gives a theoretical **≤62.5 Hz**
  shared with the ping and polls. Whether the firmware accepts faster writes is unknown.
- **Motor order: `l` = left grip, `r` = right grip, `lt` = left trigger motor, `rt` = right trigger motor.**
  Confirmed from the UI test pages: `setVibrate(0,0,255,0)` when LT is pressed fully and
  `setVibrate(0,0,0,255)` for RT (`app.b810d600.js`, test-page `popupkeyCombination`). The trigger page calls
  `app_setVibrate(0,0,e,t)` with the LT/RT values (same file).
- **Range 0–255, unscaled.** The UI passes raw trigger values (0–255) and `255,255,0,0` for a 5 s grip
  test (`third/gen4/gen3.js`, `app.b810d600.js`). `chartoHex` writes the low byte. Linearity and dead band are unknown.
- The profile comment at `kp70.js:681-691` says firmware motor routing depends on the profile's
  `shake_openmode` (`kp70c.js:487-490`: 0 = grips and triggers together … 5 = "default game
  protocol"). It also says **trigger-motor data from the host is only honoured in mode 5 and only over Bluetooth to PC**.
  That comment describes the `motor_interface` profile fields. Whether it also gates `0x16 lt/rt`
  is **unknown**. This is the most important thing to probe.
  **Hardware, 2026-12-19 (KP70C dongle):** `betop_probe.py rumble` steps `trigL` and `trigR`
  (`02 16 00 00 80 00`, `02 16 00 00 00 80`) made **no trigger vibration**; the grips did vibrate.
  So on the dongle the host's trigger-motor bytes are ignored, consistent with that comment. Trigger
  feedback there has to go through `0x56` (Gun for kicks or rhythm; Follow copies the grip motors).
  Wired and Bluetooth with `shake_openmode` 5 are untested.

### 3.4 `setFuncReset` (0x36)

The app sends it only before reloading or restoring a profile (`kp70.js:3006`, `3331`, `3358`). Its effect
isn't documented. Most likely it resets runtime "function" state (turbo, macro, mapping) before new
config arrives (inferred). The JS gives **no evidence that it stops motors**. The bridge should use
`0x16 00 00 00 00` to stop rumble, and treat `0x36` as caution until the probe shows what it does.

### 3.5 Test mode (0x17)

- Entered with `02 17 01`. The pad acks with header `0x17`. The app then polls `0x35` every 100 ms
  (`kp70.js:3860-3863`, `1820-1827`).
- **No exit command exists in the JS.** `exitMode` (0x31) is a mode/profile restore and is never sent in test
  mode (`kp70.js:3758`). Presumably the pad leaves test mode on power cycle or reconnect (unknown).
- Test mode is used only by the factory build (`test_mode = 0` hard-coded, `kp70.js:310`). In that build
  it is preceded by `getMac` (0x27) and followed by MAC pairing writes (`kp70.js:2354-2459`).
- Ping is suppressed in test mode (`kp70.js:1361`).
- **Recommendation: the bridge must not use test mode.**

---

## 4. Input and IMU

### 4.1 `0x15` base info reply

Confirmed, `kp70.js:1525-1541`, `kp70c.js:1770-1787`.

| Byte | Field | Notes |
|---|---|---|
| 0 | `0x02` | |
| 1 | `0x15` | |
| 2 | `bat_level` | UI shows it as a percentage bucketed by 25 (`transitionQuantity`, `app.b810d600.js`). Range 0–100 (inferred) |
| 3 | ? | unused (commented-out fw fields used bytes 2–4) |
| 4 | `charge_state` = low nibble | UI shows "charging" when `== 1` (`app.b810d600.js`). High nibble unknown |
| 5–6 | ? | unused |
| 7–8 | `panel` raw, u16 LE | `getPanel(v) = floor((v + 175) / 350) + 1` (`kp70.js:2868-2870`). Looks like an ADC-coded module or faceplate ID |
| 9–10 | `panel_mask`, u16 LE | bit (id−1) = panel active (`kp70.js:2872-2876`) |

### 4.2 `0x25` key event reply (21 bytes)

Confirmed, `kp70.js:1468`, `1551-1610`, struct `kp70.js:397-433` / `kp70c.js:412-453`.

- Bytes **2..11**: `keyevent_raw`, the physical controls (10 bytes).
- Bytes **12..20**: `keyevent`, the controls after profile mapping. Only 9 bytes are read, so its byte 9 is never filled in.
- Struct bitfields are packed **LSB-first**, little-endian (`profile_helper.js:104-140`, `56-74`):

| Offset in block | Field |
|---|---|
| 0 | LX (u8, centre 0x80) |
| 1 | LY |
| 2 | RX |
| 3 | RY |
| 4 | LT (u8 0–255; the app treats ≥10 as pressed, `kp70.js:1577`) |
| 5 | RT |
| 6 | bit0 Up, 1 Down, 2 Left, 3 Right, 4 Start, 5 Back, 6 LS, 7 RS |
| 7 | bit0 LB, 1 RB, 2 FN, 3 PROFILE, 4 A, 5 B, 6 X, 7 Y |
| 8 | bit0..5 M1..M6, 6 AI, 7 AXIS |
| 9 | bit0 LT (digital), 1 RT (digital), then KP70C: 2 LTOUCH, 3 RTOUCH (touch joystick); remaining bits reserved |

- The app flips the X axes after decoding: `LX = revert_mid(LX, 0x80)` and the same for RX (`kp70.js:1573-1574`,
  `joyconn.js:157-174`, i.e. `256 − v` with a ±1 nudge at the edges). So the wire X axes are
  inverted relative to what the app displays. Raw Y is left as-is.
- **Usability as an input path:** this is a polled request/response at 250 ms in the PC app. It is a
  diagnostic snapshot, not a stream. Whether the pad answers at 125–1000 Hz is unknown. T3.3/T3.5
  should keep XInput or the pad's standard input report as the input path, and use 0x25 as a fallback only if the
  probe shows a high poll rate.

### 4.3 `0x35` / `0x45` factory test data: the only IMU path in the JS

Confirmed, `kp70.js:1612-1660`, `kp70c.js:1872-1926`. Requires test mode (§3.5).

| Byte | `0x35` (KP70) | `0x35` (KP70C) | `0x45` (both) |
|---|---|---|---|
| 2–3 / 4–5 / 6–7 | gyro X/Y/Z int16 LE | same | same |
| 8–9 / 10–11 / 12–13 | accel X/Y/Z int16 LE | same | same |
| 14 | `mode_sw` (mode switch position) | same | same |
| 15–16 | n/a | `cali_result` u16 | `lx_adc` u16 |
| 17 | n/a | `stick_level_l` u8 | `ly_adc` (17–18) |
| 18 | n/a | `stick_level_r` u8 | |
| 19 | n/a | `stick_touch`: bit0 L, bit1 R | `rx_adc` (19–20) |
| 21–50 | n/a | n/a | ry, lt, rt ADC, then lx/ly/rx/ry max, lx/ly/rx/ry min, lt/rt max, lt/rt min (u16 LE each) |

- Scale hint: the factory check expects a flat pad to read `acc2 ≈ 4000 ± 300`, `acc0` in [−400, 0],
  `|acc1| ≤ 200` and `|gyro| ≤ 70` (`kp70.js:2294-2320`). That fits about **4096 LSB/g (±8 g)** with Z up
  (inferred). Gyro scale unknown.
- **No IMU stream exists outside test mode in the JS.** Gyro is otherwise used only inside the
  firmware (体感 mapping to stick, keys or mouse, `kp70c.js:582-604`, and the sensor-calibration flag
  `enter_Sensor_Cal`, `kp70c.js:669-670`, set through a profile write). For DualSense gyro the
  bridge needs either test-mode polling (≤10 Hz in the app, factory-only, risky) or a gyro field in the
  pad's normal HID input report. That has to be found by T1.2 (descriptor) or T1.3 (capture).

---

## 5. Model differences (protocol only)

Diffed function by function. kp70c1–c4 and kp70a1/kp70b were diffed on every line touching `chartoHex`,
`hextoChar`, `hextoShort`, `sendPack`, `setInterval`, PIDs or the `CONFIG_*` constants.

| Area | KP70 (`kp70.js`) | KP70C 6D (`kp70c.js`) | Evidence |
|---|---|---|---|
| PIDs | `0x512F` / `0x5130` | `0x5173` / `0x5174` | `kp70.js:17-18`, `kp70c.js:24-25` |
| `_setVibrate` | 6 bytes | 6 bytes + **8 explicit zeros** (14) | `kp70.js:2107-2116`, `kp70c.js:2373-2384` |
| `0x18 getRemoteInfo` + reply `cmd 8` | absent | present, used in dongle mode | `kp70c.js:2737-2742`, `1759-1767`, `2879-2884` |
| `0x55` handling | always completes init | in dongle mode with fw > 1.0.0, waits for `0x18` reply first | `kp70c.js:1788-1806` |
| `0x35` reply | 15 bytes | + `cali_result`, `stick_level_l/r`, `stick_touch` (20 bytes) | `kp70c.js:1886-1891` |
| Key-event byte 9 | LT, RT, 6 reserved | LT, RT, **LTOUCH, RTOUCH**, 4 reserved | `kp70.js:432-434`, `kp70c.js:448-452` |
| Profile size | 624 B (kp70b: 480) | 720 B (`PROFILE_SIZE`) | `kp70.js:1968-1970`, `kp70c.js:20` |
| Global config read (0x92) | commented out | active in `_syncConfig` | `kp70c.js:2925-2929` vs `kp70.js:2642-2646` |
| `checkDongle` | runs on connect | re-runs every `syncConn` tick and forces a reconnect when the device info changes | `kp70c.js:3016-3046` |
| Ping, timers, exit, framing | identical | identical | diffs above |

- **kp70c1–c4** (异环 editions): identical to kp70c except the PIDs `0x518A/B`, `0x518C/D`, `0x519B/C` and `0x519D/E`
  (`kp70c1.js:24-25` etc.). Note that PLAN §1 says "+1 each" for dongles, which is correct.
- **kp70a1**: identical to kp70 except the PIDs `0x516D/0x516E`.
- **kp70b**: identical to kp70 except the PIDs `0x515F/0x5160` and a 480-byte profile.

---

## 6. "AI adaptive trigger", trigger effects and audio haptics

- **No streaming command for trigger effects or audio exists in the JS.** The only host-driven
  feedback command is `0x16`. Confirmed: no other output builder exists in kp70/kp70c.
- Trigger "effects" are **profile settings executed by the firmware**: `config_adapt_mt[2]` (per trigger),
  `kp70.js:619-646`, `kp70c.js:697-720`:
  - `ui_type` (0 normal, 1 heavy truck, 2 kart, 3 sports car, 4 trigger lock, 5 bow, …, 8 machine gun, 10 pistol)
  - `mt_type` (0 = 阻尼 "damping/race", 1 = 震动 "vibration/gun", 2 = 射击 "shot/breakthrough")
  - `sync_motor` (trigger effect follows grip rumble)
  - parameter tables `mt_race_param[4]{start, streng}`, `mt_gun_param[5]{start, streng, start_streng, freq, start_data}` and `mt_shot_param[4]{start, streng, range, start_data}`

  Default values are in `kp70c.js:1104-1117`. The vocabulary (damping start and strength, breakthrough resistance and
  travel, trigger lock) is DualSense-like. On hardware with only a vibration motor per trigger, these
  are presumably rendered as vibration patterns keyed to trigger travel (inferred). **Correction
  (2026-11-27):** the KP70 triggers do have motorized resistance. A NetEase hands-on review describes
  a "haptic feedback servo and high-precision gear set" that "dynamically adjusts the trigger's
  resistance curve", driven live in Forza Horizon 6 by Betop's PC app from the game's telemetry
  ("Data Out" IP and port). The earlier "PLAN assumes it doesn't" came from finding no live command
  in the JS, which doesn't show that none exists. How the PC drives resistance live is open: see
  PLAN task T1.4.
- These settings reach the pad only through `setProfileData` (0x62) and are persisted by `0x13`, both
  forbidden. Whether a profile write without `0x13` changes RAM only, which would be a live path
  that never writes flash, is T1.4 lead (b). Both stay forbidden until that is settled.
- Other vibration settings in the profile: `key_motorCtrl` (0 fine, 1 strong, 2 dynamic curve), per-motor
  intensity 0–4 (`shake_*_intensity`), `shake_openmode` (§3.3), and shoulder (LB/RB) motor step patterns
  `config_lbrb_motor` (`kp70c.js:769-785`). The KP70C profile mentions **shoulder-button motors** too (`config_lbrb_motor`), but
  `0x16` carries only 4 values, and the 8 extra zero bytes on KP70C may be room for more motors (unknown).
- The "AI" features (AI vibration, AI voice) route to a native mini-app:
  `betoplib.Invoke("ClientV2", "BTSetMiniGameRounter", {routernName: "AIGames", …})` (`app.b810d600.js`,
  `kp70c.js:68-71`). The JS has no protocol for them, so they belong to T1.2 (`aipan70.exe`, `BetopGameSDK.dll`).

---

## 7. Open questions for the hardware probe (T1.3)

Ordered by impact. T1.2 status is marked per item; details are in the
[native-layer appendix](#appendix-native-layer-t12). New hardware questions from T1.2 are items 14–16.

1. **HID collection**: which interface carries report ID 2? Check usage page `0x00FF` / usage `0x03`.
   Read `InputReportByteLength` and `OutputReportByteLength` (64 or 65?), and work out whether to use output or feature reports.
   Check this for the pad wired and for the dongle.
   **T1.2: mostly answered statically.** Usage Page `0x00FF` (exactly, not `0xFF00`), Usage `0x0003`, matched by
   hidapi `usage_page`/`usage`. Both Betop stacks write with `WriteFile`/`hid_write` (an output report on the interrupt
   OUT path), never feature reports or `HidD_SetOutputReport`. The buffer is 64 bytes **including** the `0x02` report ID,
   zero-padded. Hardware still has to confirm `OutputReportByteLength == 64` on the pad and the dongle.
2. **Vibration without handshake**: does `02 16 l r lt rt` (zero-padded) drive motors right after open,
   with no ping, `0x11` or `0x55`? Test each motor alone at 64/128/255. Confirm the motor order l, r, lt, rt.
3. **Trigger motors vs `shake_openmode`**: do `lt` and `rt` work in the pad's default profile, on wired and on the
   dongle? Does it matter whether the motor bytes go through XInput or this channel?
   **T1.2: XInput part answered.** Betop's `xinput1_3.dll` is the stock, Microsoft-signed XInput 1.3 with no
   trigger exports, and no component uses Windows.Gaming.Input trigger rumble. XInput cannot reach the trigger
   motors. Gating by `shake_openmode` is still open; see the `0x56` TriggerMode side selector (item 14).
4. **Auto-stop timeout**: hold a constant non-zero vibration and stop sending. Does it stop by itself, and
   after how long? The app refreshes every 4 s.
5. **Max write rate**: send 0x16 at 60/125/250/500 Hz and measure latency, dropped updates and
   ping-reply health. Check whether writes block for 16 ms.
   **T1.2: Betop's pacing confirmed.** The `.node` writes one queued report, then `Sleep(HidWriteDelay = 16)`,
   so all commands together run at ≤ about 55–60 reports/s. The firmware limit is still open.
6. **Ping**: is it required for anything? What happens when it stops? Capture the reply bytes (mode,
   profile, app_channel nibbles) and check whether ping makes the pad change mode or LED.
7. **`0x15` payload**: measure `bat_level` across charge levels (0–100 or 0–4?) and `charge_state`
   while plugged in, unplugged and full. Decode bytes 3, 5 and 6.
8. **`0x25` poll rate**: how fast does the pad answer? Do the raw axes match XInput, with X inverted?
9. **`0x36` effect**: does it stop motors? Does it change any visible state? Run it once, with care.
10. **`0x31 exitMode`**: is it needed after a ping-only session? What happens without it?
11. **IMU outside test mode**: capture the pad's normal input reports while rotating it, wired and on the
    dongle, and look for 3×int16 gyro and accel. Don't enter test mode unless that comes up empty and a
    power cycle is confirmed to clear it.
    **T1.2: no native IMU path found.** No component reads gyro or accel outside the factory flow. The capture is still needed.
12. **KP70C extra 8 bytes in 0x16**: do non-zero values there drive the shoulder motors? Only consider this after
    T1.2 static evidence; the default is zeros.
    **T1.2: answered, no.** Every write is zero-padded to 64 bytes, so the 8 zeros never change the wire bytes. Betop's
    KP70C app (`newAIPan.exe`) sends the 6-byte `02 16 …` form to the KP70C as well. Nothing puts data in bytes 6–13.
13. Does KP70 (non-C) firmware reply to `0x18`?
14. **New (T1.2): `0x56` TriggerMode.** *(T1.4: it selects the trigger side, 0 = left, 1 = right, not on/off; see the T1.4 appendix.)* Betop's AI apps send `02 56 01 00` / `02 56 00 00` from a
    `TriggerMode` class. Is it volatile? Does it change whether `0x16 lt/rt` drives the trigger motors? Probe only after
    items 2–3, once, with a power-cycle check afterwards.
15. **New (T1.2): dongle bootloader identity.** Confirm that a normal dongle enumerates as VID `0x20BC` and never
    as `0x20DD` (bootloader). The bridge must ignore any `0x20DD` device.
16. **New (T1.2): unsolicited input on the vendor collection.** Do any input reports arrive on `0x00FF/0x0003`
    without a request, and with which report IDs? Betop forwards everything it reads there without filtering.
17. **New (2026-11-28): KP70C shoulder motors.** The KP70C profile configures LB/RB motors
    (`config_lbrb_motor`, `config_motor_common.shake_lbrb_openmode`: 0 = follow the game, 1 = follow
    the grips), but no command found drives them directly. Do `0x16` bytes 6–13, always zero in
    Betop's code, reach them? The probe forces those bytes to zero today, so testing needs a probe
    change and its own review. Hypothesis only.

---

## 8. Citations (index)

- Constants: `kp70.js:4-26`, `kp70c.js:5-31`
- Transport: `kp70.js:1247-1348` (writecb/readcb), `1350-1363` (ping), `1903-1907` (sendPack); `joyconn.js:1-49`, `176-268`
- Reply parser: `kp70.js:1469-1901`; `kp70c.js:1705-2173`
- Request builders: `kp70.js:1915-2134`, `2169-2493`; `kp70c.js:2181-2402`, `2438-2770`
- Lifecycle: `kp70.js:2544-2702` (sync cycles), `2714-2827` (connection), `3757-3888` (exit, init, timers); `kp70c.js:2820-2985`, `4176-4310`
- Struct packing: `profile_helper.js:8-140`, `177-186`
- Key event struct: `kp70.js:397-433`; `kp70c.js:412-453`
- Profile structs (motor, 体感, adaptive trigger): `kp70.js:612-700`; `kp70c.js:466-800`
- UI call sites: `re/betop-asar-js/third/gen4/static/js/app.b810d600.js`, `re/betop-asar-js/third/gen4/gen3.js`
  (search `app_setVibrate`, `setVibrate(`, `bat_level`, `transitionQuantity`)
- Registration and HID: `kp70.js:3796-3818`; `kp70c.js:4215-4237`

---

## Appendix: native layer (T1.2)

This pass was static only. The Betop binaries were read as bytes and never loaded, registered or run. It used PE
header, import, export and resource parsing (`pefile`), ASCII and UTF-16 string extraction, and small targeted
disassembly windows (`capstone`, a pip library) around string and import cross-references. `Get-AuthenticodeSignature`
read the signatures only. The tools are in `re/tools/` (`pe_static.py`, `xref.py`, `calls.py`, `callctx.py`, `near.py`,
`findbytes.py`, `immscan.py`, `usagescan.py`, `bytescan.py`). The dumps and disassembly excerpts are in `re/native/`
(git-ignored). Run the tools with `re/.venv/Scripts/python -I`.

Addresses are virtual addresses in the named file. Image bases: `20261125.node` `0x10000000` (x86),
`aipan70.exe` `0x400000` (x86), `newAIPan.exe` `0x140000000` (x64). Confidence uses the same labels as the rest
of this document.

### A.1 What each binary is

| File | What it is | Touches the pad? | Evidence |
|---|---|---|---|
| `resources/app/20261125.node` (export name `betoplib.node`) | Electron addon behind `betoplib.Invoke("JoypadConnHelper", …)`. MFC and cJSON, with **hidapi 0.10.0 linked statically** (exports `hid_*`). Also contains firmware updaters (`CUpdateManager`) | **Yes**, the main HID path for the config app | export table; string `0.10.0` at file `0x2b953c`; `RegisterDev2` handler `0x1007074d` |
| `bin/aipan70/aipan70.exe` | "AI pan" overlay for KP70 / KP70B / KP70A1 / KP20D / KP40D / PG01A (no KP70C). Imports `hidapi.dll` (0.10.0) | Yes | imports `hid_write`, `hid_read_timeout`; strings `KP70Device …` |
| `bin/newAIPan/newAIPan.exe` | x64 successor overlay for the **KP70C family**, KP70, KP20E*, KP40E, KP50* | Yes | 894 `kp70c` strings; `Created KP70CDevice`; PID `0x5173` at `0x14009c24b` |
| `bin/*/BetopGameSDK.dll`, `bin/BetopJoyCommon.dll` | MFC UI / login / macro helpers (`CheckLogin`, `HandleAIFunc`, `SetJoypadType`, `GetKeyMacro`, …) | **No.** No HID, hidapi or SetupAPI imports | import tables |
| `bin/xinput1_3.dll` | **Stock Microsoft XInput 1.3**, DirectX 9.18.944.0 (2007), Authenticode **Valid**, signed by Microsoft Corporation | No (it is a system library) | version resource; `Get-AuthenticodeSignature`; exports in §A.2 Q4 |
| `fw_pg01a.dll` | Jieli "Firmware Upgrade DLL 1.6" (`JL_upgradeDevice`, `JL_setDualUbootMode`, …) for PG01A-class pads | Firmware only, **not KP70** | exports, version resource |
| `bin/extfw/BetopFirmwareExt.exe` | Host for the `fw_pa1/pa2/v1ns/hw_sbd3` updater DLLs (`isp_getdevVIDPID`) | Firmware only, **not KP70** | strings |

### A.2 Answers

| # | Question | Answer | Confidence | Evidence |
|---|---|---|---|---|
| Q1a | `RegisterDev2` arguments | `RegisterDev2(vid, pid, usagePage, usage, reportIdPrefix, reportLen, mfrFilter, productFilter, serialFilter)`. Stored as a 0x40-byte record: `+0` vid, `+4` pid, `+8` usage page, `+0xC` usage, `+0x10` report-ID prefix, `+0x14` report length, then three strings | confirmed | handler `0x1007074d` reads JS args 2–10 and calls `0x1006e890`, which logs `RegisterDev:%d,%d` |
| Q1b | Is the `0xff` usage page really `0xFF00`? | **No.** The matcher compares `(u16)hid_device_info.usage_page == 0xff` exactly. `0xFFFF` means "any". **Vendor collection = Usage Page `0x00FF`, Usage `0x0003`.** newAIPan has the same pair as the packed constant `0x000300FF`, labelled `"profile_status"`, in its KP70C registration. The firmware updater looks for the same `0xFF/3` pair on the bootloader | confirmed | `.node` `0x1006ee10`–`0x1006ee32` (`cmp word [info+0x18]`, `cmp word [info+0x1a]`, hidapi 0.10 x86 struct layout); newAIPan `0x14009c1ba`, match at `0x1400565bd`; aipan70 9× `0x300ff` (e.g. `0x439d07`); updater `0x10082200`–`0x1008220b` |
| Q1c | Is the 5th arg (`-1`) the interface number? | **No.** It is the **report-ID prefix**. If it is ≤ `0xFF`, the native layer puts it at byte 0 of each write and strips byte 0 from each read. `-1` (`0xFFFFFFFF`) means "the data already starts with the report ID". That is why the KP70 JS sends `"02…"`. Device matching ignores both the 5th and 6th args | confirmed | writer `0x1006b1c7` (`cmp [cfg+0x10], 0xff; ja`), reader `0x1006b127`; finder `0x1006ed80` never reads them |
| Q1d | Is 64 with or without the report ID? | **64 including the report ID.** Each write is `memset(buf, 0, 64); memcpy(buf, data, n); hid_write(dev, buf, 64)`, with `buf[0] = 0x02` coming from the JS. `SendData` rejects payloads over 63 bytes. Reads are `hid_read_timeout(dev, buf, 64, 1 ms)`. newAIPan does the same: it allocates `OutputReportByteLength` bytes (logged as `"OutputReportByteLength = "`), zero-fills them, copies the command and calls `WriteFile`. So `OutputReportByteLength` is very likely **64** (report ID + 63) | confirmed for the app's behaviour; inferred for the descriptor value | `.node` `0x1006b2e6`–`0x1006b355`, `0x1006f639` (`cmp len, 0x3f`), `0x1006af37`; newAIPan `0x140059c66`–`0x140059d25` |
| Q1e | Write API | **`hid_write` → overlapped `WriteFile`** (an output report on the interrupt OUT pipe). **No `HidD_SetOutputReport`** in any import table or string. `HidD_SetFeature` is only resolved dynamically inside hidapi's `hid_send_feature_report`, which has **no internal callers** in the `.node`. aipan70 and newAIPan import neither `HidD_SetFeature` nor `hid_send_feature_report`. newAIPan's raw path uses its own `CreateFile` + overlapped `WriteFile` with a timeout (`"hid_write timeout after"`, `"CancelIoEx not settled"`) | confirmed | import tables; `.node` strings `0x2b94a8`; call-site scan found 0 callers of `0x100b8250` |
| Q1f | Write pacing | Each device has its own I/O thread: a 1 ms read, then pop **one** queued packet, write it, then **`Sleep(HidWriteDelay)`** (16 ms for KP70/KP70C). The TX queue is capped at **100**; `SendData` returns -1 and drops packets beyond that. hidapi 0.10's `hid_write` also waits for the write to complete. In practice that is ≤ about 55–60 reports/s for ping + polls + vibration together. `HidWriteEnc` (`+0xAC`, 0 for KP70) would pass bytes 1..n through a 256-byte substitution table at `0x102a8460`. newAIPan sleeps 300 ms before its on/off buzz | confirmed | `SetHidWriteDelay` → helper `+0xA8` (`0x100764f4`); `0x1006b363`–`0x1006b373` (`push [ebx+0xa8]; call Sleep`); queue cap `0x1006f690` (`cmp [q+0x10], 0x64`) |
| Q2a | How "AI adaptive trigger" / AI vibration drives the pad | **Not by streaming.** The overlay apps change firmware behaviour by **profile writes** (`0x62` + save `0x13`; strings `CfgSync write profile diff block`, `[TRIGGER_CTRL] UpdateProfile`, `[TRIGGER_WRITE] … ui_type mt_type`). The trigger "modes" are the `config_adapt_mt` profile fields (§6). Their `Vibration` handler maps `mode/leftIntensity/rightIntensity/left/rightTriggerIntensity` onto profile setters, not onto `0x16` | confirmed (profile writes); inferred (no live trigger stream) | aipan70 `0x40a220` calls profile-impl vtable `+0x70/+0x74/+0x78`, then `+0x14`; newAIPan strings `0x174898`, `0x177f40` |
| Q2b | Is `0x16` used? | Only as an on/off buzz: `02 16 (L?FF:00) (R?FF:00) 00 00` after `Sleep(300)`, and "stop" as `02 16 00 00 00 00` sent 3 times. Always the **6-byte** form, KP70C included. No analog stream and no rate loop | confirmed | newAIPan `0x140037770` / `0x140037ac0` (`0x1602` immediates); aipan70 `0x4378b7` / `0x437b40` |
| Q2c | Other command bytes in the AI apps | `0x15` battery poll ("ReadBattery"), `0x25` key snapshot ("ReadAI", used to detect the AI key), ping ("ReadHeart"), `0x13` save, `0x62` profile write, **`0x56`** = `TriggerMode` (T1.4: trigger side selector, not a toggle) (`02 56 01 00` right, `02 56 00 00` left; RTTI `.?AVTriggerMode@@`, vtable `0x14017b5d0` slot 7), **`0x86`** = macro-record key command (KP70C; replies on `0x65`), `0x85` (another device class). `0x56` and `0x86` **are not in the asar JS** | confirmed (bytes); inferred (meaning of `0x56`) | aipan70 `0x408424` / `0x408500`, `0x450e78`, `0x450d18`, `0x4417cc`; newAIPan `0x14004aa69` / `0x14004ab35`, `0x1400374ea`, `0x1400b6cac` |
| Q2d | Audio or screen capture? | **Screen capture: yes**, for recording and screenshots (Windows.Graphics.Capture via `CreateDirect3D11DeviceFromDXGIDevice`, GDI fallback, Media Foundation sink writer). **Audio capture: none** in any shipped binary (no `IAudioClient`, `mmdevapi` or loopback). "Audio Haptics" (`PAGE_VOICEPRINT_HAPTICS`, "Get Audio Haptics first") and per-game "AI adaptive" come from **downloaded helpers that are not in this install**: `btGameCenterDet.exe`, `bt*det.exe`, `btMusicMode.exe`, `AudioRecord.exe` (`game_monitor.json`; the `.node` process list at `0x2b2e88`). Helpers talk to the overlay over a local JSON IPC (UDP `127.0.0.1` and named pipe `aipanPipe`, `messageType: gamepadCommand`, ≤ 2048 bytes) with high-level fields (`leftTriggerIntensity`, `leftTriggerSequence`, `mode`, light colours). The overlay turns those into device operations, mostly profile writes | confirmed (imports, strings); unknown (what the helpers send internally) | imports of both AI exes; newAIPan strings `0x177b00`–`0x177ef0`, `0x1815d0`; `newAIPan/hidapi.dll` PDB path `re4-detection-demo` |
| Q3 | IMU outside factory mode? | **No evidence anywhere.** The only sensor strings are profile fields executed by the firmware (`enter_Sensor_Cal`, `CAL_Sensor_sucess`, `feeling_joyMsKbMapping`) and a factory QC API in the `.node` (`QCSensorState`, `QCJoypadGUID`, `QCFWVer`, belonging to an older device family). No opcode tables, no `0x35`/`0x45` builders and no gyro/accel parsing in the native layer | inferred (absence) | string search of all targets (§A.4) |
| Q4 | `xinput1_3.dll` | **Stock Microsoft**, not a proxy. Exports are exactly the XInput 1.3 set: 1 `DllMain`, 2–8 (`XInputGetState`, `SetState`, `GetCapabilities`, `Enable`, `GetDSoundAudioDeviceGuids`, `GetBatteryInformation`, `GetKeystroke`), plus unnamed ordinals 100–103 (`XInputGetStateEx`, `WaitForGuideButton`, `CancelGuideButtonWait`, `PowerOffController`). No trigger-motor exports. The `.node` imports `XINPUT9_1_0!XInputGetState` and loads `xinput1_3` for its "360 tester" (`XInputSetState`, 2 motors only). **No XInput path to the trigger motors exists**, and nothing uses Windows.Gaming.Input | confirmed | export table; signature `Valid`; `.node` strings `0x2a4718`–`0x2a479c` |
| Q5 | Report descriptor, other report IDs, full-state input report on the vendor interface | **No descriptor bytes** in any binary (searched for `05 FF 09 03`, `06 00 FF 09 03` and gamepad descriptor prefixes). No report ID other than `0x02` is ever written to the vendor collection. The `.node` forwards **every** 64-byte read to JS without filtering on report ID. The JS polls `0x25` at 250 ms, and both AI apps poll `0x15`/`0x25`, which suggests the vendor collection does **not** stream full state by itself. newAIPan's reader dispatches on the header nibble (`cmp …, 9` jump table) after `hid_read_timeout(…, 64, 10 ms)`. A second collection named `"key_status"` exists in newAIPan's matcher, but **KP70C registers only `profile_status`** | confirmed (no descriptor; one report ID in use); inferred (no stream) | `.node` `0x1006b0de`–`0x1006b164`; newAIPan `0x14005660a`, `0x14009c1ba`, `0x14005c446` |
| Q6 | Dongle, bootloader and update modes | (a) The normal dongle is VID `0x20BC`, PID = pad PID + 1, same protocol ("alternate device"). (b) **VID `0x20DD` is the bootloader identity**, with the *same* PID and the same `0x00FF/0x0003` collection. The updater re-enumerates `hid_enumerate(0x20DD, pid)` after the handshake. (c) **Update handshakes found: wire `0x14`** (`02 14 01 00 00 00 01|02`, reply `02 14 … 02/03`) in updater types 0xF and 0x11, and **wire `0x0F`** = firmware-frame tunnel (`02 0F <7E-framed chunk ≤ 61 B … CRC16 E7>`, reply `02 0F … 22`) in type 0x13 = KP70 (`SetUpdateInfo 0, 19, "KP70_gamepad.bin"`). (d) `fw_pg01a.dll`, `BetopFirmwareExt.exe` and `BootCommander.exe -s=xcp` belong to other model families | confirmed (bytes, VIDs); inferred (that `0x14` applies to KP70) | `.node` `0x10081f00`–`0x1008220b`, `0x10082990` (`0x10082e4a` frame `7E 06 01 22…`, `0x10082f80` `0x0F02`), `0x100832b0`; update-type switch at `0x1006c3ca` |

### A.3 Consequences for the bridge

1. **Open the HID collection with Usage Page `0x00FF`, Usage `0x0003`** (not `0xFF00`) on VID `0x20BC`, pad PID or
   dongle PID. Write **64-byte** buffers with byte 0 = `0x02`, zero-padded (better: pad to the reported
   `OutputReportByteLength`), using `WriteFile` / `hid_write`. Read 64-byte input reports. Do not use feature reports.
2. **Pace writes yourself.** Betop never sends faster than one report per 16 ms, and the firmware has only been
   exercised at that rate. Start the bridge at ≤ 60 reports/s total and treat higher rates as a T1.3 measurement.
   Coalesce vibration updates (newest wins) instead of queueing them.
3. **The feedback path stays `0x16`.** No better host feedback channel exists in the native layer: no PCM/voice-coil
   path, no trigger-effect stream, no XInput trigger rumble. Adaptive-trigger "modes" are firmware profile settings
   (forbidden writes). `0x56` is the only unexplained live command (T1.4: a trigger side selector) and needs a careful probe.
4. **Extend the deny-list** with wire bytes **`0x14`** (bootloader entry), **`0x34`** (image verification, added
   2026-11-28, §2b), **`0x0F`** (firmware tunnel), **`0x56`** (until probed) and **`0x86`** (macro record), on top of
   everything already listed in §0/§2. Safest rule: deny any
   byte whose low nibble is `0x4` or `0xF`.
5. **Never open VID `0x20DD`.** If one is present, the device is in its bootloader. Report "updating / bootloader"
   and stay away.
6. **No IMU** is reachable statically. DualSense gyro emulation depends on the T1.3 capture of normal input
   reports. Plan for "no gyro" as the default.

### A.4 What stays unknown, and what needs hardware

- The real HID report descriptor: `OutputReportByteLength`/`InputReportByteLength` on the pad and the dongle, and any extra
  collections such as `key_status` (T1.3 item 1).
- Whether `0x16 lt/rt` is gated by `shake_openmode` or by the `0x56` TriggerMode side selector (items 3, 14).
- The firmware's maximum write rate and its motor auto-stop timeout (items 4, 5).
- What the downloaded helpers (`btGameCenterDet.exe`, `btMusicMode.exe`, …) compute. They are not in this install.
  Their IPC is high-level JSON, and they may also have their own `hidapi.dll` access (newAIPan's `hidapi.dll` was built
  from a "re4-detection-demo" tree).
- Disassembly that could settle the rest without hardware, if it is ever wanted: newAIPan `TriggerMode` vtable
  `0x14017b5d0` slots 2–8 (when `0x56` is sent and whether a profile write follows it), and the KP70C device read
  dispatcher after `0x14005c446` (which reply headers and report IDs it accepts). Both are short functions.

---

## Appendix: resistance research (T1.4)

Static analysis only, 2026-11-27. Two independent council members (Claude Sonnet 5.5 and Claude
Haiku 5.5) researched the same leads. Where they disagreed (the meaning of `0x56`), the disassembly
was checked directly. VAs are `newAIPan.exe` (base `0x140000000`) unless another image is named;
aipan70 VAs use base `0x400000`.

### T1.4.1 Answer

> **Corrected 2026-11-28 by T1.4.5.** The downloaded helper `btGameCenterDet.exe` sends live trigger
> effects itself with **`0x56`** (`02 56 side type params…`), straight to the pad through its own
> `hidapi.dll`. It does not go through the overlay's profile writer, and no `0x62`/`0x13` builder was
> found in it. The text below is the original 2026-11-27 answer, written before the helper was available.

No live resistance opcode was found. Resistance appears to come from **firmware presets in the
profile** (`config_adapt_mt`: `ui_type`, `mt_type`, preset `id`, with `mt_race_param`/`mt_gun_param`/
`mt_shot_param` tables), and Betop's "live" AI mode most likely switches presets. Confirmed and
inferred steps are marked:

1. A **downloaded per-game helper** (for Forza Horizon 6: `btGameCenterDet.exe` per
   `bin/newAIPan/game_monitor.json`; the `.node` also names `btfh6det.exe`) presumably binds the
   Forza "Data Out" port. No shipped binary contains a Forza listener or packet parser.
2. The helper sends JSON (`messageType: "gamepadCommand"`) to the overlay over loopback UDP:
   **newAIPan `127.0.0.1:23768`** (bind at `0x140053e4f`, KP70C overlay) or **aipan70
   `127.0.0.1:23770`** (bind at `0x4389db`). There is also a named pipe (`newAIPanPipe` / `aipanPipe`).
   Trigger fields: `leftTriggerSequence` / `rightTriggerSequence`, each a preset index string
   `"0x0N"` (found in newAIPan; one member found them absent from aipan70). How often the helper
   sends them is unknown. *(Confirmed in newAIPan.)*
3. CfgSync, the overlay's profile writer, sends changed 48-byte blocks (`CONFIG_PROFILE_BLOB_SIZE = 48` on the PC channel, `kp70c.js:8`, `kp70.js:7`)
   with **`0x62`** and, when the diff queue drains, sends the flash save **`0x13`**
   (`QueueNextDiffBlockLocked` `0x14002eb10` → `SendSaveConfig` call at `0x14002ec78`; aipan70 call
   at `0x430342`, and a `02 13` immediate at `0x4417cc`). Within CfgSync, neither member found a write that isn't followed by a save; other
   callers of the HID write function were not enumerated. *(Confirmed for CfgSync.)*
4. That a trigger preset change from the helper goes through CfgSync is **inferred**: one member
   traced the JSON handler to `setMode` → `UpdateProfile` (the profile cache that CfgSync diffs);
   the other could not confirm the path.

If that holds, Betop's live resistance is preset switching and **each switch writes flash**. Either
way, the bridge must not copy that at DualSense effect rates.

KP70C presets (`bin/newAIPan/res/lang/en.json` `trigger.preset.0..13`, checked; index ≤ `0x0D` accepted per one member, `cmp dl,0xd`): Normal, Heavy
Truck, Formula Kart, Sports Car, Bow, Greatsword, Fist, Club, Machine Gun, Charge Gun, Pistol,
Sniper, Trigger Lock, Vibration.

### T1.4.2 Findings per lead

| Lead | Finding | Confidence |
|---|---|---|
| (a) Forza telemetry | Not in this install. Helper downloaded from Betop's CDN (`.node` string `://game.cdn.betophall.com/`, SQLite `DownloadList`); `config.ini` `downpath=C:\betopapps` absent here. Overlay side of the hop (loopback UDP JSON, ports above) confirmed by both members | Overlay hop: confirmed. Helper behaviour: unknown |
| (b) Profile write without save | **Unclear.** For: the JS writes profile blocks without saving for trigger calibration (`app_setBaseConfig(key, val, nosave)`, `kp70c.js:3171-3202`; `CAL_LRT_sure` `kp70c.js:3452`; `app_setAppCalc` (`kp70c.js:3410`) saves pending edits first, then writes the calibration flags without arming a save and reads results back), and `_syncConfig` writes every 500 ms while the save is debounced ~1 s (`kp70c.js:2948-2952`). That suggests `0x62` takes effect before any save, though calibration flags may be a firmware special case. Against: both overlays' profile writer (CfgSync) saves after writing; calibration flags may be special-cased by firmware; nothing ever leaves a resistance setting unsaved on purpose | Design-level evidence only |
| (c) `0x56` | **Trigger side selector, not an on/off toggle** (corrects T1.2 item 14). Sender `0x14004aa30` reads `[obj+0x18]`: 0 → `02 56 00 00`, 1 → `02 56 01 00` (`cmp al,1` at `0x14004ab0f`), any other value → no packet. `TriggerMode::setProperty` (`0x1400529a0`) rejects side ≥ 2 ("invalid trigger side=%d") and stores the side there (`0x140052a51`); the JSON handler stores `key != "leftTriggerSequence"` there (`0x140051df2`, compared string at `0x1401791b8`). So 0 = left, 1 = right. Vtable slot 7 (`0x140052c00`) stores 0 or 1 and sends; for any other argument it skips the store and resends the old value. One member found that neither the trigger page's apply nor the JSON apply sends `0x56` (not confirmed by the other). The left/right naming follows the JSON key, not a hardware test. Who calls slot 7, and what the pad does on receipt, are unknown | Semantics: confirmed (checked directly). Effect on pad: unknown |
| (d) Helpers | `btGameCenterDet.exe` (generic, 72 games incl. FH4/5/6, FM), per-game `bt*det.exe`, `btMusicMode.exe`, `AudioRecord.exe`. Launched as `"<path> <int>"` by the `.node`; gated by a resource pack; per-game flags in `AIDetectionConfig.json` (`AITrigger`, `AIVibration`, ...) | FH6 mapping (`game_monitor.json`), 72 games, CDN string, `config.ini` `downpath`: checked. `btMusicMode.exe`, the `"<path> <int>"` launch format and `AIDetectionConfig.json` keys: one member's reading. Internals: unknown |

### T1.4.2b Betop's "supported games" (checked 2026-11-27)

- **The 72-game list is Betop's own detection, not native game support.** `bin/newAIPan/game_monitor.json`
  maps 72 game executables to Betop helpers (`btGameCenterDet.exe` for 67; per-game `btb1det`, `btgsdet`,
  `bttlou1det`, `bttlou2det`, `bteldenringdet`). It includes games with no DualSense trigger support on PC
  (Elden Ring, Sekiro, Genshin Impact, Hollow Knight Silksong, Fallout 4, The Witcher 3, Dave the Diver), so
  the helpers can't be reading the game's own trigger effects. newAIPan carries per-game screen-capture
  names (`pbz_red_screenCapture`, `falldown_gray_screenCapture`, ...), which suggests the helpers recognise
  game events (inferred), and then drive presets through the overlay as described above.
- **"Native game" trigger vibration exists, over Bluetooth only.** The trigger-vibration mode list
  (`shake_openmode`) offers "Follow Grip Vibration", "Custom Trigger Travel" and "Native Game (Bluetooth
  Only)": "uses supported in-game trigger vibration over Bluetooth only" (asar UI strings; Chinese
  "原生游戏震动(需通过蓝牙连接方可生效)"). That is trigger *vibration* from games, probably Xbox-style
  impulse-trigger rumble over Bluetooth (inferred), not resistance. It matches the earlier profile note
  that host trigger-motor data is honoured only in that mode over Bluetooth, which is a risk for `0x16`
  trigger motors on wired/dongle (hardware item).
- **Consequence for the bridge:** games with native DualSense support send their real trigger effects to
  the virtual DualSense, which is richer input than Betop's detection. The open problem stays the output
  side: a safe way to make the pad's resistance follow.

### T1.4.3 Recommendation

- **Bridge now:** keep vibration "by meaning" (`docs/design/betop-feedback.md`) until the `0x56`
  effect probe (T1.4.4 probe 1b) passes on hardware. **Probe 1b passed on 2026-12-19 (T1.4.6):** design
  the DualSense effect → `0x56` mapping next, with a re-send at most every 500 ms while an effect is active.
- **Deny-list:** `0x13 0x23 0x33 0x27 0x37 0x22 0x62 0xA2 0xE2 0x14 0x0F 0x86` stay forbidden in
  the bridge and in the general probe, and `0x34` was added on 2026-11-28 (§2b). `0x56` stays off
  the allow-list until probe 1b and a review.
- **Preferred resistance path (2026-11-28, T1.4.5):** `0x56` live effects. They are the path Betop's
  own helper uses for real-time effects, they skip the profile writer, and their types (Race, Gun,
  Shot, Follow) match the DualSense effect families the translator already classifies. If probe 1b
  shows resistance, design the mapping DualSense effect → `0x56` type and parameters, rate-limited,
  values clamped to 0–100 (the helper drops packets with any of bytes 2–7 above 100).
- **Fallback path:** the `0x62` write without `0x13` (probe 3). It is only needed if `0x56` turns out
  to do nothing on wired/dongle. Not needed: `0x56` works on the dongle (T1.4.6), so probes 2 and 3 are dropped.

### T1.4.4 Hardware probes (hand-run only, after the basic captures)

Pad wired, Betop's apps closed, one test per run, `info` capture before and after.

1. **`0x56` side select.** Send `02 56 00 00` once, then `02 56 01 00` once. Never send any side
   value other than 0 or 1. Watch **both** triggers, plus any reply with header `0x56` and any change
   in `0x25`/`0x21` replies. Expect nothing visible by itself (it selects a side). Stop on any motor
   noise or stuck trigger. (T1.4.5: this is type None, so it most likely clears that trigger's effect.)
1b. **`0x56` live effect (proposal, needs review before it goes in the probe).** Right trigger only, a
   weak Race effect, then clear it: `02 56 01 01 00 14 00 00` (side 1, Race, start 0, strength 20,
   both damp bytes 0), press the trigger, then `02 56 01 00` (None). Every byte from 2 to 7 stays
   ≤ 100, as the helper enforces. Then power-cycle and confirm the trigger is back to normal (the
   effect should not persist). Parameter order is inferred from the effect JSON, see T1.4.5.
2. **Read the trigger profile block (read-only).** Needs the profile-read command (`0x52`), not yet
   in the probe. Handshake: `0x21` ping first; never add `0x11`; if `0x52` gets no reply, stop.
   Offsets computed by `re/tools/profile_layout.py` (see the profile-layout appendix; checked
   against `PROFILE_SIZE`). `config_adapt_mt[0]` and `[1]` are 53 bytes each and span three
   48-byte blocks, so read all three:
   - KP70C: `[0]` bytes 404–456, `[1]` bytes 457–509. Read blocks 8, 9, 10: `02 52 18 0C`,
     `02 52 1B 0C`, `02 52 1E 0C`. Sports-car strength: byte 413 (`[0]`, block 8) and byte 466
     (`[1]`, block 9).
   - KP70: `[0]` bytes 263–315, `[1]` bytes 316–368. Read blocks 5, 6, 7: `02 52 0F 0C`,
     `02 52 12 0C`, `02 52 15 0C`. Sports-car strength: byte 272 (`[0]`, block 5) and byte 325
     (`[1]`, block 6).
   - Which index is the left trigger is not stated in the JS; `[0]` = left is the likely reading.
   Both strength offsets assume Sports Car (`mt_race_param[2]`; the JS comment orders the table
   heavy truck, kart, sports car, trigger lock). For another preset, use its `streng` byte.
   Confirm the read shows the race-damping preset (`mt_type == 0`) and note its `id` before going on.
3. **`0x62` write without save, then power cycle.** Only after (2) works and after a separate review.
   - Precondition: set the **Sports Car** preset on both triggers in Betop's app and save it there
     (your own action), then close the app. Otherwise a strength change may have no effect and read
     as a false negative.
   - Write the block from a **fresh probe-2 read in the same session** with **exactly one byte
     changed** (the strength byte), so activation and calibration flags stay as they were. Never send `0x13` or `0x23`.
   - Feel the trigger, power-cycle, re-read. Reverted = the write did not survive a reboot (a
     RAM-only path likely exists). Survived = persistent, probably flash: stop, and restore by
     writing the original block once.

### T1.4.6 Hardware results (KP70C on the dongle, 2026-12-19)

Run with `tools/betop_probe.py trigger` (Betop's apps closed, idle check passed every run). Logs:
`docs/protocol/captures/KP70C-trigger-dongle-*.txt`. Firmware 1.0.5 on pad and dongle.

| Run | Packet | Re-send | What the person felt |
|---|---|---|---|
| 1b, ×3 | `02 56 01 01 00 14 00 00` (right, Race, start 0, strength 20) | once | resistance on the right trigger at first, then normal again within the 10 s hold |
| 1b-refresh | `02 56 01 01 00 28 00 00` (strength 40) | every 500 ms, 15 s | slightly stronger than 20; held the whole 15 s, no drop |
| 1b-start | `02 56 01 01 3C 14 00 00` (start 60, strength 20) | every 500 ms, 15 s | free first part of the pull, then weak resistance late: **byte 4 = start, byte 5 = strength** |

| 1 Gun | `02 56 01 02 00 1E 1E 14 00 00` (start 0, strength 30, start strength 30, freq 20) | 500 ms | **kicks** |
| 5 Gun | `02 56 01 02 00 32 00 14 00 00` (strength 50, start strength 0) | 500 ms | stronger kicks than run 1: **byte 5 = strength, byte 6 = start strength** |
| 2 Shot | `02 56 01 03 00 1E 1E 00 00` (start 0, strength 30, range 30) | 500 ms | **like a sniper trigger** (a wall, then a break) |
| 3, 4 Follow | `02 56 01 04 00 1E 00 14 00 00`, then `… 00 3C 01 63 00 00` | 500 ms | nothing (grips silent) |
| 6a Follow | `02 56 01 04 00 3C 01 63 00 00` + grips pulsing 1 s on / 1 s off (`02 16 78 78 00 00`) | 500 ms | **the trigger buzzes with the grips** |
| 6b Follow | as 6a with the last byte (`followVibration`) = 1 | 500 ms | the same; no difference felt |

Every run ended with `02 56 00 00` and `02 56 01 00`. After a power-cycle the trigger felt normal.

**Confirmed:**
- `0x56` sets live trigger resistance over the 2.4 GHz dongle, with no flash or profile write.
- Layouts, bytes from 2 (parameter order = key order in Betop's `effect.json`, and the helper's parser
  stores them in that order; Race and Gun order also checked by feel):

  | Type | Bytes 2… | Feels like |
  |---|---|---|
  | 0 None | `side 00 00 00` | clears the trigger |
  | 1 Race | `side 01 start strength t1 t2` | resistance from `start` on, scaled by `strength` |
  | 2 Gun | `side 02 start strength start_strength freq t1 t2` | repeated kicks |
  | 3 Shot | `side 03 start strength range t1 t2` | a wall, then a break (weapon trigger) |
  | 4 Follow | `side 04 start strength threshold freq t1 followVibration` | the trigger motor copies the grip vibration (`0x16` grips) |

  `t1`/`t2` are the trailing bytes, kept at 0 (for Follow, `t2` is the helper's `followVibration` flag,
  parser `0x1402cce4b`–`0x1402cce72`; setting it changed nothing that could be felt). Side 1 is the right trigger.
- An effect **expires after a few seconds** (roughly 4–5 s, from the person's report) unless the same packet
  is re-sent. Re-sending every 500 ms holds it. This matches the helper's "expire send" strings.
- Effects are not kept across power-off. Type None clears the effect.
- No reply comes back on `0x56`.

**Not shown:** the trigger travel from `0x25` reached 255 on every press, so a Race effect at strength
≤ 40 does not stop the trigger. Press speed varied too much for travel timing to measure resistance.

**Wired (USB cable, PID `0x5173`), same day:** Shot (`02 56 01 03 00 1E 1E 00 00 00`, re-sent every 500 ms)
felt the same as on the dongle, so `0x56` works wired too. Wired capture `KP70C-wired-20261219-123648.txt`:
vibration writes 250/s at about 4 ms each (as on the dongle, so the 4 ms is the pad's USB interval, not the
radio); `0x25` replies about 22/s (dongle about 12/s), raw block (bytes 2–11) at rest on both links, mapped block
live; wired replies carry no trailer, while dongle replies end in 2 checksum-like bytes plus `E7`; `0x18` gets no
reply wired (it is dongle-only).

**Grip order confirmed** (2026-12-19, slow `rumble` run): byte 2 = left grip (the heavy motor), byte 3 = right grip.

**Shoulder buttons (`0x76` sub `01`), wired, same day:** `betop_probe.py shoulder` sent
`02 76 01 side 01 A0 14` (one step, strength 160, time 20, a pattern from Betop's Lies of P config) four times
per side, then `02 76 01 side 01 00 01` to both sides. Felt: **feedback when the shoulder button is clicked**,
a press effect rather than a vibration that plays by itself. So the KP70C has haptic actuators in LB/RB, and
`0x76 01` sets their press feedback. Side 0 = LB, side 1 = RB (confirmed). After the strength-0 step at the end
of the run, both buttons felt normal again without a power-cycle, so `02 76 01 side 01 00 01` clears it.
No reply on `0x76`.

**Trigger presets (`0x76` subs `02`/`04`), the bytes (static, 2026-12-19; tried on hardware, nothing felt, see below).**
The builder `0x1401de880` compares the preset name (GBK) and fills a 31-byte body: a step count, then
`count` × 3 bytes, the rest zero. The sender `0x1401de000` makes `02 76 mode side` + that body (35 bytes) and
sends only side 0/1. Of the builder's 61 call sites, 50 pass mode 2 (48 of them with 无, usually to both sides
as a reset; once each 棍棒 and 跑车) and 11 pass mode 4 (Formula Kart ×5, Machine Gun ×4, Greatsword, Club).
No call passes 3 or 5. What the three step bytes mean is unknown: the middle one ramps 30 → 230 in 蓄能枪
(Charge Gun), so it is probably a strength; the third looks like a time. `tools/betop_probe.py`
`TRIGGER_PRESETS` holds the same bodies, read from the builder's stack stores.

| Probe name | Betop | count | steps (b1, b2, b3) |
|---|---|---|---|
| none | 无 | 1 | (0, 100, 1) |
| heavy-truck | 重卡车 | 1 | (22, 200, 10) |
| formula-kart | 方程式卡丁车 | 1 | (13, 200, 10) |
| sports-car | 跑车 | 1 | (20, 200, 10) |
| bow | 弓箭 | 1 | (7, 200, 10) |
| greatsword | 重剑 | 4 | (9, 50, 2) (5, 130, 5) (16, 150, 20) (18, 100, 10) |
| fist | 拳 | 1 | (15, 200, 3) |
| club | 棍棒 | 3 | (14, 130, 5) (5, 110, 3) (9, 150, 3) |
| machine-gun | 机枪 | 8 | (9, 100, 3) (0, 100, 1) × 4 |
| charge-gun | 蓄能枪 | 6 | (22, 30, 2) (22, 50, 3) (22, 80, 5) (22, 120, 8) (22, 170, 10) (22, 230, 20) |
| pistol | 手枪 | 1 | (9, 150, 3) |
| sniper | 狙击 | 4 | (10, 150, 5) (0, 100, 10) (9, 200, 2) (18, 150, 10) |

An unknown name falls through to the 无 body. `betop_probe.py preset` sends exactly these bodies in mode 2 or 4,
re-sends on each pull (as Betop does on the LT/RT rising edge), and ends with mode 2 + 无 to both sides plus
`0x56` None to both sides.

**Hardware, same day: nothing felt.** Four runs on the right trigger: Pistol mode 4 wired (19 sends, one per pull);
Sniper mode 4 wired (8 sends); Pistol mode 2 on the dongle (17 sends); and Pistol mode 4 on the dongle, sent once
(`KP70C-preset-*-20261219-1520*`/`-1521*`/`-1522*`). Every write succeeded and the pulls show in `0x25`
(travel 0 → 255), but the user felt nothing on any pull, and there was no reply. So on KP70C fw 1.0.5 these
packets alone do nothing. *Inferred:* the 3-byte steps look like vibration timelines (compare the
shoulder's strength/time pairs), and the KP70C's trigger motors do not respond to `0x16` either. These
presets may drive trigger rumble the pad doesn't have, or doesn't enable outside Betop's Bluetooth mode.
A later re-test on the dongle (Machine Gun, mode 4, 14 sends, `KP70C-preset-dongle-20261219-180033.txt`) also gave nothing, while a `0x56` Shot run just before it (`KP70C-trigger-dongle-20261219-175917.txt`) worked as before. Not pursued: `0x56` is the working trigger path.

Paired with `0x56` Follow, as Betop sends it in its Resident Evil and RDR2 paths (preset, then
`02 56 01 04 00 64 00 32 00 00` or strength 1; `0x1402ab870`, `0x1402a7622`; struct type +5, side +6, Follow
params +0x11): Machine Gun mode 4 with strength 100 and with strength 1, and mode 2 with strength 100,
on the dongle (`KP70C-preset-dongle-20261219-1807*`/`-180803`). Still nothing.

**Why (confirmed, static): the presets are trigger *vibration* for the KP40E, not the KP70C.** The preset
sender `0x1401de000` checks capability flag `+0x344` and looks the pad's VID/PID up in its own device list
(`+0x80`). The config loader `0x1401df6ed`–`0x1401df751` fills the flags from the JSON keys `AIVibration` (+0x340),
`AITrigger` (+0x341, `0x56`), `AIShoulder` (+0x342), `AILight` (+0x343) and `AIVibrationTrigger` (+0x344), and
the device lists from `VibrationShankType`, `ShoulderShankType`, `TriggerShankType`, `AILightShankType` and
`VibrationTriggerShankType`. Betop's app builds that JSON (`20261125.asar`, `check()`): `TriggerShankType =
adaptTriggerGamepadModel` when `adaptTriggerShakeType < 3`, `VibrationTriggerShankType =
adapt40eTriggerGamepadModel` when it is `> 1`, and `AIVibrationTrigger = true` only for type 2. "40e" is the
**BTP-KP40E** ("BEITONG KP40 Haptic Feedback Elite", `kp40e.js`), a pad with haptic trigger motors. So the
KP70C gets `0x56` resistance, and the KP40E gets these vibration timelines. That fits the KP70C ignoring both
these presets and the `0x16` trigger-motor bytes. There is no fix on the KP70C side: the nearest
equivalent is a `0x56` effect (Gun for Machine Gun, Shot for Pistol/Sniper, Race for the vehicles), or Follow plus a
grip pattern.

**Trigger rumble through `0x16` does nothing on the dongle** (see §3, motor order), so `0x56` is the only
trigger feedback path there.

**Gun is trigger vibration, and `freq` is close to Hz (2026-12-19, dongle).** Betop's app defines its
"Vibration" preset as Gun intensity 90, start force 5, freq 87 (`kp70c.js` `mt_gun_param[4]`); sent live with
`0x56`, the user felt it as a buzz. `betop_probe.py gun-sweep` then ran Gun (start 0, intensity 60, start
force 5) through 12 freq values for 3 s each, recorded by a phone microphone (DroidCam) next to the right trigger
(`KP70C-gunsweep-dongle-20261219-192016.txt`; the audio stays local). Loudness-envelope and tone spectra per step:

| freq | 1 | 3 | 6 | 10 | 15 | 20 | 30 | 45 | 60 | 70–100 |
|---|---|---|---|---|---|---|---|---|---|---|
| measured Hz | 2.2 | 3.5 | 8.3 | 14.4 | 19.4 | 23.2 | 32.6 | 46.6 | 66.8 | unclear |
| how | kicks | kicks | kicks | kicks | kicks | kicks + tone | tone | tone | tone | quiet (−63 to −65 dB) |

From 1 to 60 the rate is roughly freq + 2…4 Hz (freq + 7 at 60). Up to about 20 the sound is separate kicks with
clean harmonics (8.3, 16.6, 24.9 at freq 6). From about 30 it is a continuous tone at the same rate, which is the buzz. The
louder low steps (−47 to −54 dB against −58 to −65 above 30) fit a motor that can swing fully only at low rates.
The trigger was not held fully down in every step (the logged minimum travel varies), and freq 70–100 were too quiet
to measure, so the top end is unconfirmed. Steps 1 and 3 made sound with the trigger at rest, so with start 0
Gun vibrates without a press. The top end (70–100) is a fast, low-amplitude buzz: too fast for a 30 fps camera and, per the user, too faint for the phone microphone, whose noise suppression probably removes it. It is **assumed** to keep following freq ≈ Hz. A second sweep at intensity 90 (freq 40–100,
`KP70C-gunsweep-dongle-20261219-195648.txt`, sound spectrum 20–1000 Hz) put the strongest tone at 181 Hz for freq 40
and at 193–199 Hz for every freq from 60 to 100 (freq 50: 100.6 Hz). So at high intensity the top of the range
sounds alike, probably the motor's own resonance near 200 Hz, and freq above about 60 changes little. *Open:* the
exact curve above 60.

**Still open:** wired mode; Multiple; what `freq`, `range`, `threshold` and the trailing bytes do in
detail; the exact expiry time; whether the left trigger (side 0) behaves the same.

### T1.4.5 The downloaded helper `btGameCenterDet.exe` (static, 2026-11-28)

**Source.** The user turned on AI Adaptive for Forza Horizon 5 in Betop's app (no controller
connected). The app was already running from another install
(`translate-controller-app2\betopgame\uQPyfSxx\`), and its helper lives in
`bin\GameCenterDetApp23\`: `btGameCenterDet.exe` (x64, 4.5 MB, PE timestamp `1795588773`, unsigned)
next to `hidapi.dll`, `opencv_world480.dll`, `onnxruntime.dll`, `DirectML.dll`, `AudioCaptureLib.dll`,
`CONFIG\` (per-game JSON) and `DATA\` (47 model folders, 210 MB). Copied to the git-ignored
`betopgame/uQPyfSxx/bin/GameCenterDetApp23/`. Dumps: `re/native/GameCenterDetApp23_*` (pe_static.py).
Read as bytes only; the helper was never run by us (Betop's app had launched it, pid seen in `tasklist`).
VAs below use base `0x140000000`.

**What it is.** One binary holding many game modules (`GameSpace\<Game>\bt*det.cpp` paths). Most
modules recognise HUD elements with YOLO models (`YOLOV5/8/26@AISpace`, screen capture through
DXGI/WGC/GDI, per-resolution ROI JSON); a few read game telemetry over UDP instead. **Forza Horizon
4/5/6 share one module**, `ForzaHorizon\btfhdet.cpp` (`fh4app|fh5app|fh6app`): it binds a UDP socket
on `127.0.0.1` (port from `btfhdet_data.ini`) and logs `isRaceOn`, `Speed`, `Gear`, `LapNumber`.
That is Forza's "Data Out" telemetry. Forza Motorsport has `btfmdet.cpp`; two other modules listen on
UDP 0502 and 0520. *(Confirmed: imports `bind`/`recvfrom` and no `sendto`; strings.)*

**It writes to the pad itself.** It imports `hid_enumerate`, `hid_open_path`, `hid_write` and `hid_read`
from its own `hidapi.dll` (one `hid_write` call site, `0x1401e164e`, a generic buffer writer). Its device
table names `BTP-KP70A`, `BTP-KP70A1`, `BTP-KP70C`, `BTP-KP70C1`, `BTP-KP70C2`, KP40D/E, KP50D, KP20D/E
and PG01A. So the earlier picture (helper → JSON → overlay → CfgSync `0x62` + `0x13`) is not how
effects reach the pad: the overlay hop exists, but this helper also has a direct path. *(Confirmed:
imports. Which path a given game uses was not traced.)*

**`0x56` is the live trigger effect.** Builder `0x1401dccc0` allocates a 42-byte (`0x2a`) buffer and
fills it from an effect struct `e`:

| Byte | Value | Source |
|---|---|---|
| 0 | `0x02` | report id |
| 1 | `0x56` | command |
| 2 | side: 0 or 1 | `e+6`; picks which per-side "last effect" string is updated |
| 3 | type 0–5 | `e+5`; jump table at `0x1401dd58c`, `ja` past 5 skips building |
| 4… | type parameters, then `e+0x30`, `e+0x31` | per type, below |

| Type | Name (string the builder stores) | Bytes 4… | Effect JSON keys, same count (order inferred) |
|---|---|---|---|
| 0 | `NULL` | `e+30 e+31` | `type:None` |
| 1 | `Race` | `e+7 e+8 e+30 e+31` | `start`, `streng` |
| 2 | `Gun` | `e+9 e+A e+B e+C e+30 e+31`; if `e+B` > 100 it is replaced by `e+A` | `start`, `start_streng`, `streng`, `freq` |
| 3 | `Shot` | `e+E e+F e+10 e+30 e+31` | `start`, `range`, `streng` |
| 4 | `Follow` | `e+11 e+12 e+13 e+14 e+30 e+31` | `start`, `streng`, `threshold`, `freq` |
| 5 | `Multiple` | a count, then a list of segments, then `e+30 e+31` | timelines in effect JSON |

- After building, it **drops the packet if any of bytes 2–7 is above 100** (`cmp byte ptr [rcx+N], 0x64`
  at `0x1401dd291`–`0x1401dd2c7`), matching the log "Trigger effect param 0x%02X clamped to 0x64
  (DevCenter drops >100)". Then it keeps a per-side copy (left `+0x128/+0x140`, right `+0x148/+0x160`),
  most likely to skip repeats (strings "drop repeat", "queue", "expire send"). *(Confirmed: disassembly.
  Repeat-dropping: inferred from strings.)*
- `e+0x30`/`e+0x31` trail every type. The effect log prints `Damp(L=%d/%d R=%d/%d)`, two numbers per
  side, so these are probably damping values. *(Inferred.)*
- The effect names and parameter families match the profile's preset tables `mt_race_param`,
  `mt_gun_param`, `mt_shot_param` (§6 / T1.4.1), so `0x56` most likely sets the same resistance motor
  model live, without touching the profile. *(Inferred.)*
- The overlays' `02 56 00 00` / `02 56 01 00` (T1.4.2 (c)) are this command with type 0 (None) and no
  parameters: probably "clear this trigger's effect". *(Inferred; consistent with the layout.)*

**No flash writes found in the helper.** The command-byte scan (`xref.command_stores`, the same one
`opcode_coverage.py` uses) finds `0x56`, `0x16` (grip/trigger vibration, `0x1401dd62b`), `0x15`
(battery), and the low-confidence hits `0x12`, `0x3F`, `0xAF`, `0xE7`, `0xFF`, which have no visible
packet build. It finds **no `0x13`, `0x23`, `0x33`, `0x62` or other deny-listed byte**. The scan only
catches packets built by immediate stores, so this is strong but not complete evidence.

**Effect vocabulary across the 13 games in `CONFIG\` (effect.json):** `Follow` (freq 6–99, streng
1–100, start, threshold 0–2), `Gun` (start, start_streng, streng, freq 0–99), `Race` (start,
streng 1–69), `Shot` (start, range 0–55, streng 5–70), `None`. Rules also have shoulder (LB/RB)
timelines and `isBullet`. Summary script: run `effects.py` over `CONFIG\` (kept in the session
scratchpad, not in the repo).

**Open:**
- The Forza module's mapping from telemetry (speed, gear, …) to a `0x56` effect was not traced.
- Whether the pad honours `0x56` over the dongle as well as wired, and whether effects persist after
  power-off: hardware (probe 1b).
- The exact meaning of the two trailing damping bytes, and the `Multiple` segment format.

---

## Appendix: profile layout (computed, 2026-11-28)

`re/tools/profile_layout.py JS VAR` reads a struct of bit widths from a model's JS (for example
`appset_baseData_o`) and lays it out the way `profile_helper.js` `convProfilePos` does: declaration
order, LSB first, little endian, no padding. It prints byte, bit, width and 48-byte block for each
field. The computed sizes equal the sizes the JS declares, which checks the model:

| Struct | KP70C (and C1–C4) | KP70 (and A1) | KP70B | Declared |
|---|---|---|---|---|
| `appset_baseData_o` (profile, `0x52`/`0x62`) | 720 B, 997 fields | 624 B, 816 fields | 480 B | `PROFILE_SIZE = 720` (`kp70c.js:20`); `getProfileData(0x1, 0, 624)` (`kp70.js:1970`) |
| `appset_globalData_o` (`0x92`/`0xA2`) | 48 B (activation flag, PC and NS profile selection) | 4 B (activation flag) | | |
| `appset_macrobuf_o` (`0xD2`/`0xE2`) | 160 B per macro: 32 steps × {key 8, keyboard flag 1, hold 13, next 13, reserve 5} bits | 160 B | | `MACRO_SIZE = 160`; KP70 reads `macroid * 160` (`kp70.js:2000`) |
| `appset_keyEvent_o` (`0x25` reply body) | 10 B | 10 B | | §4.2 |

This is the layout Betop's software writes. The firmware is the authority: confirm with the
read-only probe 2 before relying on any offset.

### KP70C profile sections (`kp70c.js`, 720 bytes, blocks of 48)

| Bytes | Blocks | Section | What it holds (from the JS comments) |
|---|---|---|---|
| 0–3 | 0 | `activateFlag` | `0xC3A5963C`, written on save |
| 4–11 | 0 | `config_base_index0` | light type and RGB, flash on vibration, breathing rate, light off, damping visualisation, dock wake, `key_motorCtrl` (0 fine, 1 strong, 2 dynamic curve) |
| 12–15 | 0 | `config_base_index1` | light brightness; trigger and grip vibration strength 0–4 per side; `shake_openmode` (§3.3) |
| 16–19 | 0 | `config_base_index1_subsidiary` | trigger-vibration travel point per side, quick trigger per side, turbo rate and mode, trigger curve (high/low performance) |
| 20–31 | 0 | `config_adv_led` | left and right RGB, rate, brightness, per-side off, animation |
| 32–89 | 0–1 | `config_stick_index0[2]` | per stick: mapping target, sensitivity curves (two curves plus a custom one), dead zone |
| 90–117 | 1–2 | `joyMsKbMapping[2][7]` | pad, mouse and keyboard key mapping |
| 118–163 | 2–3 | `config_feeling_index5`, `feeling_reverse`, `feeling_joyMsKbMapping[12]` | motion (gyro) mapping: target (stick, keys, mouse), sensitivity, activation button, axis inversion, mouse dead zone, curve |
| 164–167 | 3 | `config_mouse_index6` | mouse mode: which stick moves and scrolls, speeds, button mapping |
| 168–171 | 3 | `config_function_index7` | calibration flags (touch, sticks, triggers, motion), sleep timeout |
| 172–363 | 3–7 | `macro_turbo_0[MAP_KEY_MAX]` | per button: default or macro, turbo rate and mode, screenshot mode, 3 mapping targets |
| 364–403 | 7–8 | `macro_fun[MACRO_KEY_NUM]` | per macro: long press or click, loop on/off, loop time |
| 404–509 | 8–10 | `config_adapt_mt[2]` | adaptive trigger per trigger (§6): `ui_type`, `mt_type`, `id`, `sync_motor`, race / gun / shot parameter tables |
| 510–513 | 10 | `config_perf` | polling rate: 0 = 500 Hz, 1 = 1000 Hz |
| 514–521 | 10 | `config_trigger[2]` | trigger travel: start, end, valid start, valid end (0–255) |
| 522–569 | 10–11 | `config_stick_touch[2]` | **KP70C only:** touch-sensitive sticks. On touch and release: key, macro or camera turn, source stick, ratio and speed, motion on touch |
| 570–637 | 11–13 | `config_lbrb_motor[2]` | **KP70C only:** shoulder-button motors: strength 0–4, curve (crisp, soft, heavy), 10-step pattern |
| 638–651 | 13 | `config_motor_common` | **KP70C only:** shoulder motors follow the game (0) or the grips (1); preset or custom curve |
| 652–699 | 13–14 | `profile_name` | 48 bytes |
| 700–719 | 14 | `config_reserve` | 20 bytes |

### KP70 profile sections (`kp70.js`, 624 bytes)

Same building blocks in a different order, with no touch sticks or shoulder motors:
`config_base_index0/1/subsidiary` 4–16, `config_stick_index0` 17–40, `joyMsKbMapping` 41–68,
motion 69–100, mouse 101–104, functions 105–108, `macro_turbo_0/1` 109–262, **`config_adapt_mt` 263–368**
(blocks 5–7), `config_adv_led` 369–378, `config_perf` 379–382, `macro_fun` 383–394,
`second_curve_coordinate` 395–410, `config_AI` 411–422, `config_reserve` 423–455, `motor_interface`
456–463, `customize_curve_coordinate` 464–479, `macro_turbo_2` 480–567, `config_reserve1` 568–623.

### KP70 vs KP70C (6D) at a glance

| | KP70 | KP70C (6D) |
|---|---|---|
| Commands | §2 table | the same plus `0x18` remote FW info (dongle) |
| `0x16` vibrate | `02 16 gL gR tL tR` | the same plus 8 zero bytes (meaning unknown, §7 item 17) |
| Key event | LT/RT bits | adds `LTOUCH`/`RTOUCH` (touch sticks) |
| Profile | 624 B, adaptive trigger at 263–368 | 720 B, adaptive trigger at 404–509 |
| Global config | 4 B | 48 B, read every sync (§5) |
| Extra hardware in the profile | | touch sticks, shoulder (LB/RB) motors |
| Firmware update (never) | betoplib type 19 | pad 19, dongle 20 |

### Re-checking

```
re/.venv/Scripts/python -I re/tools/opcode_coverage.py      # exit 1 lists undocumented command bytes
re/.venv/Scripts/python -I re/tools/class_opcodes.py betopgame/uQPyfSxx/bin/newAIPan/newAIPan.exe "^KP70CDevice$" 3
re/.venv/Scripts/python -I re/tools/profile_layout.py re/betop-asar-js/kp70c.js appset_baseData_o --filter adapt_mt
```
All three read Betop's files as data and never run them. They need the git-ignored `betopgame/`
and `re/betop-asar-js/` trees.
