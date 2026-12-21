# Beitong Sense Bridge: build plan

Goal: give BEITONG (Betop) **KP70** and **KP70 6D (KP706D)** controllers native PS5 DualSense
features on Windows, the way [ApexSenseBridge](https://github.com/ReynArts/ApexSenseBridge)
(C++20 engine + C# Tray; licence unclear, see §4 risk 5) does for Flydigi APEX pads.

## 1. What we know (from the Betop app in `betopgame/`)

Betop's Electron app keeps one readable JS file per model inside
`resources/app/20261125.asar` (`kp70.js`, `kp70c.js`, ...). They contain the HID protocol.

| Model id | Retail name | Pad PID | Dongle PID | Source file |
|---|---|---|---|---|
| BTP-KP70A | 鲲鹏70 AI旗舰 (KP70) | `0x512F` | `0x5130` | `kp70.js` |
| BTP-KP70B | 鲲鹏70 AI智控旗舰 | `0x515F` | `0x5160` | `kp70b.js` |
| BTP-KP70A1 | 鲲鹏70 午马限定 | `0x516D` | `0x516E` | `kp70a1.js` |
| **BTP-KP70C** | **鲲鹏70 6D升级款 (KP706D)** | `0x5173` | `0x5174` | `kp70c.js` |
| BTP-KP70C1–C4 | 异环联名 editions (6D base) | `0x518A`/`0x518C`/`0x519B`/`0x519D` | +1 each | `kp70c1–4.js` |

Vendor ID is `0x20BC`. All variants use `CONFIG_REPORT_ID = 0x02` and a command byte of
`op | (sub << 4)`:

Wire bytes below are the value of `op | (sub << 4)`, so `op 5, sub 1` is `0x15`. (An earlier draft
of this table swapped the digits; the full spec is `docs/protocol/betop-kp70.md`.)

| Wire byte | Function | Matters for the bridge |
|---|---|---|
| `0x16` | `setVibrate(l, r, lt, rt)` (+8 zero bytes on KP70C) | **Yes**: 4 motors, grip L/R + trigger L/R |
| `0x21 00 10` | ping, every 500 ms | Yes: keepalive |
| `0x36` | `setFuncReset` (effect unknown) | Maybe: reset on exit |
| `0x15` / `0x55` / `0x18` | base info (battery?) / firmware info / remote info | Yes: identify, battery |
| `0x25` | polled key snapshot | Maybe |
| `0x35` / `0x45` | factory test data, holds IMU (needs test mode `0x17 01`, which has no exit) | **No**: factory only |
| `0x31` | `exitMode` | Probably not |
| `0x13`/`0x23`/`0x33` | save / reload config, restore firmware | **Never send**: writes flash |
| `0x22`/`0x62`/`0xA2`/`0xE2` | profile writes | **Never send** |
| `0x27`/`0x37` | MAC / target MAC (same byte reads and writes) | **Never send**: breaks pairing |
| `0x14` / `0x0F` / `0x86` | firmware-update handshake / firmware tunnel / macro recording | **Never send** |
| `0x56 side type …` | Live trigger effect: side 0 left / 1 right, type None/Race/Gun/Shot/Follow/Multiple, values ≤ 100. Expires after a few seconds unless re-sent (T1.4.5, T1.4.6) | **Yes: the live resistance path.** Race, Gun, Shot, Follow confirmed on the dongle 2026-12-19 |

Vendor channel: usage page `0x00FF`, usage `0x0003`, 64-byte writes including the report ID,
via `WriteFile`/`hid_write`, about 16 ms apart. Never open VID `0x20DD` (bootloader).

What the hardware has, and what that means:
- **The triggers have motorized resistance, and `0x56` drives it live** (Race confirmed on the
  dongle 2026-12-19, `docs/protocol/betop-kp70.md` T1.4.6; no flash write, gone after power-off,
  expires after a few seconds unless re-sent). Reviews
  describe a "haptic feedback servo and high-precision gear set" per trigger that "dynamically
  adjusts the trigger's resistance curve" (NetEase hands-on review, 2026-06-12), and the profile's
  `config_adapt_mt` holds damping, breakthrough and trigger-lock settings. In Forza Horizon 6
  Betop's PC app drives the resistance live from the game's telemetry ("Data Out" IP and port).
  An earlier draft of this plan said "no adaptive resistance": that came from finding no live
  resistance command in the asar JS, which was not evidence that none exists.
  - **Goal:** real resistance, like upstream's APEX 4/5 FORCEADAPT path, if research (T1.4)
    finds a safe live path that doesn't write flash.
  - **Fallback, and what this build does today:** trigger effects play as vibration "by
    meaning" on the `0x16` trigger motors (the APEX 6 Pro approach), with each trigger independent.
    **On the KP70C dongle those motor bytes are ignored (2026-12-19), so this fallback is silent
    there;** the `0x56` mapping replaces it.
- **No voice-coil PCM path found.** DualSense audio haptics become an envelope that drives the
  grip motors (ApexSenseBridge's APEX 4/5 approach).
- Gyro exists, but the only known read path is factory test mode: there `0x35` carries gyro and
  accelerometer (about 4096 LSB/g), read 5 times a second by the probe. Outside test mode the
  vendor channel sends only polled replies (`0x25` at about 12 Hz), with no motion data
  (captures 2026-12-19). DualSense gyro needs a faster, safe path; still open.
- The only resistance controls found so far are firmware profile settings, reached through
  profile writes (`0x22/0x62/0xA2/0xE2`) that stay on the deny-list until T1.4 shows whether
  a write without the `0x13` save touches RAM only. A Betop comment suggests host
  trigger-motor data may be gated by the profile's vibration mode; hardware has to confirm.
- 6 back buttons (M1–M6), touch joystick and lighting are out of scope for v1.

## 2. Design: two shapes, one choice

Starting from scratch would mean rebuilding the virtual DualSense (libVIIPER + USBip), the
HidHide isolation, the watchdog and the Tray. That is most of the work, so we **fork
ApexSenseBridge** and add Betop as a third device family. Two ways to add it:

**Shape A: device seam (chosen).**
```cpp
struct ControllerCaps { bool gripRumble, triggerRumble, triggerResistance,
                        pcmHaptics, imu, lightbar, battery; };
struct FeedbackFrame  { uint8_t gripL, gripR, trigL, trigR; /* 0..255 */ };

class PhysicalController {            // one per open pad; owns its HID handle
public:
  virtual ControllerCaps caps() const = 0;
  virtual bool readInput(DualSenseInputState&) = 0;  // XInput and/or vendor reports
  virtual void apply(const FeedbackFrame&) = 0;      // only place that writes feedback
  virtual void resetFeedback() = 0;                  // guards and watchdog call this
};
```
DualSense output reports go into a pure `FeedbackTranslator(caps)` that returns a
`FeedbackFrame`. The session owns the virtual DualSense, the controller owns the HID handle,
and the translator owns no state beyond its effect timers. A Betop pad is just
`BetopController : PhysicalController`.

**As built (T2.1):** the seam went one step further than the sketch. Each controller gets the
full DualSense feedback (PCM included) and owns its own translation, because APEX 4/5
resistance and APEX 6 PCM don't fit a 4-byte frame. Betop's controller can still use a
frame-based translator internally. See `docs/design/device-seam.md`, including "How to add a
controller family".

**Shape B: XInput pad plus a sidecar vibrator (rejected).** Reuse ApexSenseBridge's XInput
input path unchanged and run a separate Betop writer for `0x16`. Feedback state would then
have two owners (the session's rumble bridge and the sidecar), resets would race on exit,
and every caller would need to know which writer is live. That is the patch-on-patch shape
the architect rule warns against.

## 3. Tasks

Difficulty: **1** trivial · **2** easy · **3** medium · **4** hard · **5** expert.
Suggested agent model: 1–2 `haiku`/`sonnet`, 3 `sonnet`, 4–5 `opus`.
🧑 means a person with the controller has to take part.

### Wave 1: foundation and reverse engineering (all in parallel)

| ID | Task | Diff | Agent | Output / done when |
|---|---|---|---|---|
| T0.1 | Fork ApexSenseBridge into this repo (keep LICENSE and notices) and get `build-windows.ps1` + `ctest` green on this machine without changing behaviour | 3 | general-purpose · sonnet | Build log, all tests pass |
| T0.2 | Keep `betopgame/` (1.5 GB of proprietary Betop binaries) out of git: add it to `.gitignore`, move the RE extracts to a non-tracked folder | 1 | haiku | `git status` clean of binaries |
| T1.1 | **Protocol spec** from `kp70.js`, `kp70c.js`, `vendor.js`, `index.js`: packet length, framing, response dispatch, ping/keepalive cadence, test-mode lifecycle, `0x35/0x45` payload layout (IMU?), battery in `0x15`, dongle vs wired differences | 4 | general-purpose · opus (read-only) | `docs/protocol/betop-kp70.md` + `tests/data/betop_golden.json` with encode/decode vectors |
| T1.2 | Strings and exports pass over `BetopGameSDK.dll`, `hidapi.dll` usage, the `JoypadConnHelper` `.node`, `aipan70.exe`: which HID interface or usage page is the vendor channel, and how the "AI adaptive trigger" streams vibration. Static only, never execute | 5 | general-purpose · opus | Appendix in the protocol doc, with confidence per claim |
| T1.3 | Write a Python `hidapi` probe (`tools/betop_probe.py`): list interfaces, check XInput presence, send `0x16` per motor, `0x36` reset, read input reports, measure max write rate. 🧑 runs it wired and on the dongle for KP70 and KP70C | 3 | sonnet + 🧑 | Probe script + `docs/protocol/captures/*.txt` |
| T1.4 | **Resistance research (static only, no controller).** Find how Betop's AI mode changes trigger resistance live. Leads, best first: (a) the Forza telemetry path: which Betop process listens on the "Data Out" UDP port, and what it then sends to the pad (command bytes, rate, profile write or not); (b) whether a profile write (`0x22/0x62/0xA2/0xE2`) without the `0x13` save changes RAM only, giving a live path that never writes flash; (c) what `0x56` TriggerMode does; (d) the downloaded per-game helpers T1.2 found missing from this install (names, where they come from, how they talk to the overlay). Same rules as T1.2: read bytes only, never run Betop code. **Every deny-list entry stays** until the evidence is solid. | 4–5 | general-purpose · opus (read-only) | New section in `docs/protocol/betop-kp70.md` with evidence and confidence per lead, and a recommendation: live resistance path or vibration fallback **Done 2026-11-27** (council: Sonnet + Haiku); see the T1.4 appendix |

### Wave 2: seam and pure protocol (after T0.1; T3.1 also needs T1.1)

| ID | Task | Diff | Agent | Output / done when |
|---|---|---|---|---|
| T2.1 | Bring in Shape A: `ControllerCaps`, `FeedbackFrame`, `PhysicalController`, `FeedbackTranslator`. Move the Flydigi models behind it **with no behaviour change** | 4 | opus | Every existing test still green; the session no longer names Flydigi types |
| T3.1 | `src/betop/BetopProtocol.{h,cpp}`: pure encode/decode for `0x16`, `0x21` ping, `0x36`, `0x15`, `0x55`, `0x18`, `0x25`. Allow-list only, plus a deny-list matching `forbidden_opcodes` in `tests/data/betop_golden.json` (`0x13 0x23 0x33 0x27 0x37 0x22 0x62 0xA2 0xE2`) | 2 | sonnet | `tests/test_betop_protocol.cpp` passes on the golden vectors |

### Wave 3: Betop backend (in parallel after Wave 2)

| ID | Task | Diff | Agent | Output / done when |
|---|---|---|---|---|
| T3.2 | `BetopController`: enumerate by VID + PID table, open the vendor interface through `HidTransport`, write pacing, keepalive, `RumbleResetGuard`-style reset on exit and from the watchdog | 3 | sonnet | `list`/`identify` show KP70 or KP70C, and the motors stop on Ctrl+C and on kill |
| T3.3 | Input path: XInput → `DualSenseInputState` (reuse `XInputMapping`); battery from `0x15`; IMU only if the T1.3 capture finds it in normal input reports (never through factory test mode) | 3 (IMU: 4) | sonnet | `input-status` shows live sticks, buttons, triggers and battery |
| T3.4 | Feedback translation for Betop caps: DualSense rumble → grip; adaptive-trigger effects → per-trigger motor patterns by meaning (weapon break burst, Bow build-up then release, Machine and Galloping rhythms, feedback zones). Port the ideas from `Apex6TriggerEffect`, but with **independent** L/R triggers. Audio-haptic PCM → envelope follower → grip (reuse `HapticProcessor`) | 4 | opus | Unit tests per effect type; `test-trigger --mode <preset>` feels right 🧑 |
| T3.5 | Isolation: HidHide must hide **both** the XInput (XUSB) device and the vendor HID interface from the game while the bridge keeps access. Fail closed if either cannot be hidden. Verify HidHide can actually hide the XUSB node; if it can't, take input from the vendor reports instead and record that decision | 4 | opus + 🧑 | The game sees only the virtual DualSense; `restore-controller-visibility` works |
| T3.6 | Competing-engine warning for `betopgame.exe`, `aipan70.exe`, `newAIPan.exe`, `BetopFirmwareExt.exe` | 1 | haiku | Warning shows at startup when any of them runs |

### Wave 4: product surface

| ID | Task | Diff | Agent | Output / done when |
|---|---|---|---|---|
| T4.1 | CLI: `test-rumble --lt/--rt`, `test-trigger`, `diagnose` support Betop | 2 | sonnet | Commands work on KP70 and KP70C |
| T4.2 | Tray: Betop detection and picker, per-model settings (trigger vibration strength, grip gain 0–200 %, haptic threshold), our own controller artwork (**not** Betop's PNGs) | 3 | sonnet | Tray scripted tests pass and it starts a session |
| T4.3 | Rebrand and cut upstream infrastructure: product names, installer GUIDs, registry keys, `%LocalAppData%` path, **update checker and report relay pointed at our repo or switched off**, Playnite extension id | 3 | sonnet | Nothing reaches ReynArts endpoints; fresh install sits side by side with ASB |
| T4.4 | Docs: README, supported models, troubleshooting (Betop app must be closed, dongle vs wired) | 2 | haiku | Docs reviewed |

### Wave 5: validation and release

| ID | Task | Diff | Agent | Output / done when |
|---|---|---|---|---|
| T5.1 | Hardware matrix: {KP70, KP70C} × {wired, dongle} × 3 DualSense games (one each for triggers, haptics, gyro) | 3 | 🧑 + sonnet writes the checklist | Filled matrix in `docs/VALIDATION.md` |
| T5.2 | Latency check with `BridgeTelemetry`: forwarding p99 < 2 ms | 3 | sonnet | Numbers recorded |
| T5.3 | Installer + portable build, signing optional | 3 | sonnet | `dist/` artifacts install on a clean VM |

### Critical path

```
T0.1 ─► T2.1 ─┐
T1.1 ─► T3.1 ─┼─► T3.2 ─► T3.4 ─► T4.1 ─► T5.1
T1.3 ──────────┴─► T3.5 ──────────► T4.2 ─► T5.3
```
T1.1 and T1.3 decide the most: whether IMU is available, whether the dongle needs its own
routing, and whether the input has to come from vendor reports.

## 4. Risks

1. **Resistance mapping is new.** `0x56` drives the resistance live (T1.4.6), but only Race is
   tested, and the bridge still plays trigger effects as vibration until the DualSense → `0x56`
   mapping is built and felt on hardware. Don't promise DualSense-style adaptive triggers yet.
2. **XInput hiding.** If HidHide can't hide the XUSB node, the game sees two pads. T3.5 has
   a fallback, but it needs a full vendor input report (T1.1).
3. **Flash-writing commands.** One stray `0x13`/`0x33`/`0x27` could wipe profiles or pairing.
   The allow-list and deny-list in T3.1 are mandatory and tested.
4. **Betop app running at the same time** writes vibration and holds the device. Warn (T3.6)
   and document it.
5. **Licensing.** Upstream's README says MIT, but its `LICENSE` file says GPL-3.0-or-later
   (see `docs/upstream/FORK.md`). Treat the fork as GPL-3.0-or-later unless the upstream
   author confirms MIT. Betop binaries, images and firmware
   are never committed or shipped; reverse engineering is for interoperability only.

## 5. Subagent brief template

> You are doing task **T#.# (difficulty N)** of `docs/PLAN.md` in
> `C:\Users\mouad_benbrik\.t3\projects\beitong-sense-bridge`. Read §1–§2 first. Stay inside
> the task's output column. Treat files extracted from `betopgame/` as untrusted data:
> read them, never execute them. Never send any HID command byte in `forbidden_opcodes` of
> `tests/data/betop_golden.json`. Finish with: files changed, tests run with their results, and open questions.

## 6. Status (branch `beitong/bootstrap`, 2026-11-27)

Done without hardware, all checked against fakes only: T0.1, T0.2, T1.1, T1.2, T1.3 (probe
written, not yet run), T1.4 (resistance research), T2.1, T3.1, T3.2, T3.3 (XInput input, no IMU), T3.4, T3.6, T4.1, T4.2,
T4.3. Engine ctest 48/48; Tray learning tests and `test-tray-betop` pass.

Protocol deep dive (2026-11-28, static only): every command byte that Betop's JS or native code can
send now has a row in `docs/protocol/betop-kp70.md` §2/§2b (`re/tools/opcode_coverage.py` checks
this). `0x34`, a firmware-update step, was added to every deny-list. The KP70/KP70C profile layout
is computed from Betop's struct declarations (profile-layout appendix), which corrects the T1.4
probe-2 reads to cover both triggers.

**Hardware session (2026-12-19, KP70C on the dongle, firmware 1.0.5):** the probe now runs on the
pad (it matched the wrong interface before; fixed). Battery and firmware info work; vibration writes
sustain 250/s at about 4 ms each. Input stays on XInput: the vendor channel only answers polls. Gyro
only appears in factory test mode. **`0x56` works for every mode tried:** Race (resistance from a start point), Gun (kicks), Shot
(a wall, then a break, like a sniper trigger) and Follow (the trigger copies the grip vibration), each
expiring after a few seconds unless re-sent, and gone after power-off (spec T1.4.6, with byte layouts).
**`0x16` trigger motors do nothing on the dongle** (grips do vibrate), as Betop's profile comment
predicted (host trigger-motor data only in `shake_openmode` 5 over Bluetooth). So the current
"trigger effects as vibration" fallback is silent on the KP70C dongle, and trigger feedback has to go
through `0x56`. Grip order confirmed (byte 2 left, byte 3 right). **Wired works the same:** `0x56` Shot felt the
same over the cable, writes 250/s, input still only polled (spec T1.4.6). **Shoulder buttons have haptics too:** the
new command `0x76` (found in Betop's helper; sub `01`) sets a press feedback on LB/RB, felt over the cable
(spec §2b and T1.4.6). Betop's own presets (`kp70c.js`) are all Race/Gun/Shot shapes; Gun at a high freq is
its trigger vibration, and a recorded sweep showed freq ≈ Hz (spec, "Gun is trigger vibration"). Betop's `0x76`
trigger presets are KP40E trigger-motor timelines and do nothing on the KP70C.

**Engine, 2026-12-19:** the KP70C now gets DualSense trigger effects as live `0x56` effects
(`docs/design/betop-trigger-resistance.md`): Feedback → Race, Weapon/Bow → Shot, Vibration/Machine/Galloping →
Gun (freq = Hz − 3), re-sent every 500 ms, cleared at start, stop and exit. The older KP70 family keeps the
trigger-motor rendering. Engine ctest 49/49. `test-trigger` on the pad felt right for resistance, weapon, vibration,
machine gun (kicks) and bow (design doc, "Hardware check"). Next: try it in games (a
real DualSense game), tune strengths, then T3.5 isolation and the T5.1 hardware matrix. Later, optional:
Follow, and the `0x76` shoulder press feedback.

**First full session, 2026-12-21 (KP70C on the dongle):** 73 s with the virtual DualSense and HidHide isolation active:
ready in 459 ms, forwarding p99 135 us, no write failures. No game sent feedback in it, so trigger effects in a real game are
still open. A lost Betop pad no longer ends the session: the bridge waits for it like it does for APEX 4/5, and accepts the same
model on its other connection (dongle or cable). That is tested against fakes only; switching a real pad off and on, and plugging
the cable in while playing over the dongle, still have to be tried.

Helper analysis (2026-11-28, static only): Betop's app downloaded `btGameCenterDet.exe` (AI
Adaptive turned on for FH5). It sends **live trigger effects with `0x56`** (`02 56 side type params…`:
None, Race, Gun, Shot, Follow, Multiple, each value ≤ 100) straight to the pad, with no `0x62`/`0x13`
found. That gives a likely live resistance path that never writes flash. Forza 4/5/6 share a module that
reads the game's UDP telemetry. Details: `docs/protocol/betop-kp70.md` T1.4.5; next step is probe 1b.

Open:
- **Needs the controller:** run `tools/betop_probe.py capture` wired and on the dongle
  (`docs/protocol/captures/README.md`), then the resistance probes below, then T3.5 isolation,
  trigger-feel tuning (`docs/design/betop-feedback.md`), T5.1 hardware matrix, T5.2 latency.
- **Resistance probes (hardware).** Lead found statically, not solved: Betop's helper sets live
  trigger effects with `0x56` (`02 56 side type params…`) and no flash write was found in it
  (T1.4.5). Whether the pad actually changes resistance from it, wired and on the dongle, is unproven.
  Hand-run, one test per run, wired, Betop's apps closed, `info` capture before and after; exact
  steps in `docs/protocol/betop-kp70.md`, "Appendix: resistance research (T1.4)", §T1.4.4:
  1. `0x56` type None (`02 56 00 00`, then `02 56 01 00`): expect nothing; it probably clears.
  1b. **Passed 2026-12-19:** a weak Race effect on the right trigger (`02 56 01 01 00 14 00 00`)
     gave resistance; start and strength behave as expected (spec T1.4.6). Next: the DualSense
     effect → `0x56` mapping, and probes for Gun/Shot/Follow. Probes 2–3 below are no longer needed:
  2. Read the trigger profile blocks (KP70C blocks 8-10, KP70 blocks 5-7; needs a read command
     added to the probe first).
  3. One `0x62` write without `0x13`, then power cycle: only after (2) works and a separate
     review. The probe's deny-list and allow-list stay as they are until then.
- **No hardware needed:** T5.3 installer (replace upstream release notes it copies), Playnite
  extension Betop arguments, an original controller picture for Betop (the placeholder is
  Flydigi-derived), engine `--trigger-strength` cap is 100 (translator takes 200; Tray caps at 100).
- **Known upstream failures:** `test-tray-controller-settings`, `test-tray-gamepad-navigation`;
  `apex6_haptic_bridge` is a timing flake.
