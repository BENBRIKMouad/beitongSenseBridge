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
| `0x56 01 00` / `0x56 00 00` | `TriggerMode` in Betop's AI apps (T1.2); may unlock trigger motors | Unknown: probe once on hardware |

Vendor channel: usage page `0x00FF`, usage `0x0003`, 64-byte writes including the report ID,
via `WriteFile`/`hid_write`, about 16 ms apart. Never open VID `0x20DD` (bootloader).

What the hardware has, and what that means:
- **4 rumble motors, triggers included, no adaptive resistance.** DualSense trigger effects
  can only become trigger vibration "by meaning", like ApexSenseBridge does for the APEX 6 Pro.
  The KP70 has an advantage there: each trigger has its own motor.
- **No voice-coil PCM path found.** DualSense audio haptics become an envelope that drives the
  grip motors (ApexSenseBridge's APEX 4/5 approach).
- Gyro exists, but the only known read path is factory test mode. Whether normal input
  reports carry it is unknown until the T1.3 capture.
- "Adaptive trigger" modes are firmware profile settings, written only through forbidden
  profile writes. A Betop comment suggests host trigger-motor data may be gated by the
  profile's vibration mode; hardware has to confirm.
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

1. **No mechanical resistance.** Trigger effects only vibrate. Say so in the README; don't
   promise "adaptive triggers".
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
written, not yet run), T2.1, T3.1, T3.2, T3.3 (XInput input, no IMU), T3.4, T3.6, T4.1, T4.2,
T4.3. Engine ctest 48/48; Tray learning tests and `test-tray-betop` pass.

Open:
- **Needs the controller:** run `tools/betop_probe.py capture` wired and on the dongle
  (`docs/protocol/captures/README.md`), probe `0x56` once, then T3.5 isolation, trigger-feel
  tuning (`docs/design/betop-feedback.md`), T5.1 hardware matrix, T5.2 latency.
- **No hardware needed:** T5.3 installer (replace upstream release notes it copies), Playnite
  extension Betop arguments, an original controller picture for Betop (the placeholder is
  Flydigi-derived), engine `--trigger-strength` cap is 100 (translator takes 200; Tray caps at 100).
- **Known upstream failures:** `test-tray-controller-settings`, `test-tray-gamepad-navigation`;
  `apex6_haptic_bridge` is a timing flake.
