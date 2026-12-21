# Betop in the Tray (T4.2)

How the Tray recognises, shows and starts a session for Betop KP70-family pads (KP70, KP70B,
KP70A1, KP70 6D = KP70C, KP70C1 to C4; wired or 2.4 GHz dongle). The folder and namespaces keep
their upstream names (see `rebrand.md`).

## Detection

The Tray adds a model kind `"betop"` next to `apex4`, `apex5`, `apex6` and `unsupported`. It reads
only today's engine output; nothing changed in `src/`.

| Source | Line | Used for |
|---|---|---|
| `identify [index]` (`BetopController::writeIdentity`) | `Verified: Betop KP70C (dongle)` | classification (`ParseVerifiedModel`) |
| `ASB_READY\|` of a running session (`describe()`) | `Betop KP70C (dongle)` | the same parser, prefixed with `Verified: ` |
| `list` (`printDevice`, product from `selectCandidates`) | `VID:PID      0x20BC:0x5174` | picker name, from the PID table |

`BetopControllers.TryParseIdentity` accepts `Verified: Betop KP70<suffix> (wired|dongle)`.
Anything else (`Product: Betop ...`, an unknown family such as `KP80`, a missing connection) stays
`unsupported`, the same rule as the APEX lines. APEX parsing is untouched.

The picker name ("Betop KP70 6D (dongle)") comes from the `VID:PID` line of the `list` fingerprint,
looked up in a copy of the PID table in `BetopControllers.cs`. A learning test parses
`src/betop/BetopProtocol.h` and fails if the copy drifts. Names: KP70C is "KP70 6D", KP70C1..C4 are
"KP70 6D C1".."C4", the others keep the engine id.

## Settings

Stored per model like the APEX ones (`ControllerCalibrations["betop"]`).

| Setting | Betop | Engine argument |
|---|---|---|
| Trigger strength | 0 to 100 (see below) | `--trigger-strength N` |
| Grip vibration strength | 0 to 200 % | `--vibration-strength N` |
| Haptic threshold | 0 to 95 % | `--haptic-threshold N` (with `--rumble`) |
| Grip vibration on/off | switch | `--rumble` present or absent |

Hidden for Betop: 2 kHz rate, lightbar sync and brightness, trigger-effect emulation switch, gyro
sensitivity and yaw, onboard profile slots (the selector in the game pane is hidden, not greyed out).
APEX 6 weapon presets belong to the Diagnostics window's `test-trigger --mode`, which opens APEX
pads only today, so they are hidden with the rest of that tab.

A Betop session is started with `BridgeArguments.BuildBetop`:

```
bridge-triggers --touchpad-profile <p> --trigger-strength N --vibration-strength N [--rumble --haptic-threshold N] [<device index>]
```

It never carries `--controller-calibration`, `--apex4-gyro-*`, `--apex6-rate`, `--sync-lightbar`,
`--lightbar-brightness`, `--no-zone-emulation` or `--apex-profile`. The reason is in
`BridgeOptions.cpp` and `BridgeCommand.cpp`: with `--controller-calibration` the engine fails
("No calibration supplied for the verified controller model") because `BetopController` has no
`calibrationModel()`, and `--sync-lightbar` or `--apex-profile` fail on any pad that is not an APEX.

Because the Tray cannot know the model when the dashboard window was never opened, `EngineSessionManager`
asks `identify` (the selected pad) just before it starts the engine and picks the argument set from the
answer. If the probe fails, the APEX arguments are used, as before.

### Trigger strength limit

The Betop translator accepts 0 to 200 % for trigger effects, but the engine's `bridge-triggers`
parser rejects `--trigger-strength` above 100. The Tray therefore stops the slider at
`BetopControllers.TriggerStrengthMaximum` (100) and `BridgeArguments.BuildBetop` clamps to 100. When
the engine accepts 200, raise the constant and the clamp together (a learning test fails if they differ).

## Picture

Betop's own product photos are proprietary and are not used. A Betop pad gets **no picture of its
own**: the home screen keeps the faint generic silhouette (`assets/controller-placeholder.png`, the
`ImgDashboardPlaceholder` image that already shows while no exact picture exists) and the halo and
shadow stay off. No Betop logo or copied design is involved.

Caveat: according to `assets/controller-images.sources.md`, that silhouette was derived from a Flydigi
Space Station SVG (upstream's asset). It is generic enough for a placeholder, but if this fork ships
widely it should be replaced by an original drawing. The Tray loads PNG only for these heroes, so an
original vector would need a rendered PNG next to it.

## Text

`Loc_BetopModelFamily`, `Loc_BetopGripVibrationStrength`, `Loc_BetopSettingsNote` (names the models and
says that trigger effects drive resistance on the KP70 6D models and vibration on the others) and
`Loc_ControllerTestBetopNote` are translated in all nine language files. The trigger slider uses the
shared `Loc_TriggerStrength` label, which is right for both.

## Diagnostics window

Its tests run `test-trigger`, `test-rumble`, `test-rgb`, `clear` and `test-gyro`. Since T4.1 the
engine runs `test-trigger` (every mode and weapon preset the window offers), `test-rumble` and `clear`
on a Betop pad with the same flags as on APEX, so those tabs stay. `test-rgb` and `test-gyro` refuse a
Betop pad (exit 15), so for a Betop pad (identified when the window loads) the lighting and gyro tabs
are hidden (`BetopControllers.RgbTestSupported` / `GyroTestSupported`) and a note is shown. The
Vibration tab drives the grip motors only; the trigger motors are tested from the Triggers tab or with
`test-rumble --lt/--rt` on the command line.

## Not covered

- The Playnite extension builds its own arguments (`BridgeArguments.Build`) and does not know Betop.
- Mixed APEX and Betop setups: the first supported pad is selected by default; the saved choice and
  the picker work as for several APEX pads.
