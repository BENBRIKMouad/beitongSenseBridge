# Device seam (T2.1)

The bridge session (`src/cli/BridgeCommand.cpp`) used to hold an `Apex5Device` and
build three Flydigi-bound feedback bridges itself. This note records how a second
controller family plugs in without the session naming the new family's types.

## What the session owned before

| State | Owner before | Owner now |
|---|---|---|
| HID handle, identity, async writer | session (`std::optional<Apex5Device>`) | `FlydigiController` |
| Trigger and rumble reset guards, writer stop | session locals | `FlydigiController` |
| Adaptive / rumble / Apex 6 haptic bridges | session locals, rebuilt on reattach | `FlydigiController` (`createFeedback` / `releaseFeedback`) |
| Latched async write error | session string | `FlydigiController` |
| Apex 6 motion routing guard, battery refresher, Apex 4 gyro check | session locals | `FlydigiController` |
| Last verified identity (reattach model check, summary) | session | `FlydigiController` |
| Virtual DualSense, FeedbackRouter, isolation, input loop, telemetry | session | session (unchanged) |
| Onboard profile slot, Apex 5 input transport, RGB lightbar | session | session, still APEX-only (see below) |

The session branched on the model in about 50 places (`apex4`, `apex5`, `apex6Pro`).
Most of those now ask the controller or `ControllerCaps`.

## Two sketches

**A. Frame translator (PLAN.md §2).** `PhysicalController { caps(); readInput(); apply(FeedbackFrame); resetFeedback(); }`
plus a pure `FeedbackTranslator(caps)` that turns each DualSense output report into a
4-byte `FeedbackFrame {gripL, gripR, trigL, trigR}`.

**B. Controller owns its feedback pipeline (chosen).** `PhysicalController` receives the
full `DualSenseFeedback` (HID output, audio envelope, 1 kHz and 2 kHz PCM blocks) through
`handleFeedback()`, and owns the translation behind it (`createFeedback(settings)`,
`updateTriggerPositions()`, `startFeedback()`, `quiesceFeedback()`, `resetRumble()`,
`resetTriggers()`). `ControllerCaps` holds only what the session itself branches on
(`pcmHaptics`, `reattach`).

Why B:
- A loses behaviour. APEX 4/5 send FORCEADAPT resistance commands with zone and
  periodic emulation that depend on live trigger position; APEX 6 Pro streams PCM to
  voice coils with per-effect trigger arbitration. Neither fits a 4-byte frame, so
  "the translator" would have to be per family anyway and the frame would carry nothing
  shared.
- In A the translator's timers, the writer's queue and the reset guards sit in three
  places; on exit the session has to sequence them. In B each piece has one owner: the
  controller, which also knows the right reset order (quiesce, stop writer, stop stream,
  rumble, triggers).
- Callers know less: the session never sees a Flydigi bridge type, only
  `handleFeedback` and a handful of lifecycle calls.
- A motor-only family (Betop) can still use a frame plus a pure translator *inside*
  its controller; B does not forbid it, it just doesn't force it on APEX.

## Shape

```cpp
// src/devices/PhysicalController.h
struct ControllerCaps { bool pcmHaptics; bool reattach; };
class PhysicalController {            // one per open pad; owns HID handle, pipeline, guards
  // identity: familyName, caps, info, describe, connectionName, selectionSummary,
  //           calibrationModel, battery, writeIdentity
  // input:    configureInput, beginInput, openInput -> PhysicalInputSource,
  //           tuneInput, observeInput, beginRuntime, tick, batteryTelemetry
  // feedback: establishFeedbackBaseline, restoreFeedbackBaseline, createFeedback,
  //           releaseFeedback, handleFeedback, updateTriggerPositions, pollFeedback,
  //           startFeedback, resumeFeedbackWriter, feedbackFailed, feedbackFailure,
  //           quiesceFeedback, resetRumble, resetTriggers
  // reattach: reacquire, releaseTransport, confirmReattached (only if caps.reattach)
  // report:   feedbackRoutingSummary, routingName, rumbleRouted, usesHapticThreshold,
  //           stoppedMessage, writeSummary(section)
};

// src/devices/ControllerSelection.h  (asb_core)
struct ControllerFamily { name; findCandidates(error); open(info, shouldStop, error, unanswered); };
findControllerCandidates / openControllerAt / openFirstVerifiedController / feedbackSinkFor

// src/devices/ControllerRegistry.cpp  (the one registration list)
static const ControllerFamily families[] = { flydigi::controllerFamily(), };
```

`bridge`, `list` and `identify` select through `registeredControllerFamilies()`.
`tests/test_device_seam.cpp` registers fake families through the same descriptor and
selection functions and checks that feedback, including PCM blocks, reaches the
selected controller and survives a reattach replay.

`FlydigiController` and the registry are compiled into the executable, not `asb_core`,
because the Flydigi summary output reuses `cli/BridgeTelemetry` printers.

## How to add a controller family

1. Add `src/<family>/<Family>Controller.{h,cpp}` with a class deriving from
   `devices::PhysicalController`, and a `devices::ControllerFamily controllerFamily()`
   that enumerates the family's vendor interfaces and opens and verifies one.
2. Add one line to `src/devices/ControllerRegistry.cpp`: `<family>::controllerFamily(),`
   (plus its `#include`).
3. CMake: add the new `.cpp` files to the `ApexSenseBridge` target (or a library it
   links) and a test target for the family.

Nothing in `BridgeCommand.cpp` changes. Other families skip the APEX profile, transport
and RGB blocks (`--apex-profile` / `--sync-lightbar` are refused with the existing
"require a verified Apex 5" message), and
`caps.reattach = false` keeps them out of the reattach loop until they implement
`reacquire`.

## Betop (T3.2) registration, step by step

1. `src/betop/BetopController.{h,cpp}`: `class BetopController final : public devices::PhysicalController`.
   - Owns the vendor `HidTransport` opened from the VID `0x20BC` + PID table in
     `BetopProtocol`; owns keepalive (`0x21` every 500 ms) in `beginRuntime`/`tick`.
   - `openInput`: return a `PhysicalInputSource` built on
     `platform::openXInputGamepadForDevice(0x20BC, pid, xinputIndex, error)` and
     `XInputMapping` (T3.3).
   - `establishFeedbackBaseline`: send `0x16` with zeros, arm a guard member that
     sends zeros again in its destructor; `resetRumble`/`resetTriggers`: zeros, then
     dismiss the guard.
   - `createFeedback`/`handleFeedback`: T3.4 translator (rumble to grip, trigger effects
     to per-trigger motor patterns, audio envelope to grip via `HapticProcessor`).
   - `caps()`: `{ .pcmHaptics = false, .reattach = false }`.
   - `calibrationModel()`: empty until a Betop calibration exists.
   - Never send a `forbidden_opcodes` byte; route every write through `BetopProtocol`.
2. `betop::controllerFamily()`: `findCandidates` filters `platform::enumerateHidDevices`
   by the PID table and vendor usage page; `open` creates the transport, reads base info
   (`0x15`) as the identity check and sets `identityUnanswered` on silence.
3. `src/devices/ControllerRegistry.cpp`: add `betop::controllerFamily(),` after Flydigi.
4. CMake: add `src/betop/BetopController.cpp` to `ApexSenseBridge` and link
   `asb_betop_protocol` into it.

## What remains for a full extraction

- **APEX onboard profile slot, Apex 5 input transport and RGB lightbar** are still
  inline in the session, reached through `flydigi::asFlydigi(controller)->device()`.
  They interleave with isolation (`activate` takes the original profile slot,
  `armApexInputTransportRestore`, `confirmApexProfileRestored`), rollback, input-source
  reopening and the virtual DualSense resync, so moving them needs session phase hooks
  (`afterIsolation`, `onReattach`, `restore`) rather than single calls. They are gated so
  other families never enter them.
- **Independent LT/RT recovery** (`restartIndependentTriggerStream`) still calls
  `setInputTransport` directly; it is reachable only when an Apex 5 input transport
  snapshot exists.
- **Isolation** (`TemporaryPhysicalControllerIsolation`) is APEX-topology specific; Betop
  must hide both the XUSB node and the vendor interface (T3.5).
- **Session strings and summary keys** still say "APEX" (`apex_routing=`,
  `apex_original_restored=`, "APEX verified"), as the Tray parses them. T4.3 rebrands.
- **Option names** `--apex6-*` and `--apex4-gyro-*` feed generic `FeedbackSettings` /
  `InputTuning` fields; renaming them is a CLI change, not a seam change.
- **Other CLI commands** (`clear`, `test-*`, `input-status`, `diagnose`) still open an
  `Apex5Device` through `CommandSupport` (T4.1).
- **Telemetry** keeps `apex6Stats` as a Flydigi-only field filled through
  `FlydigiController::apex6Stats()`.

## Behaviour notes

Write order on the controller is unchanged, including the shutdown order (close the
virtual DualSense, quiesce, stop the writer, stop the Apex 6 stream, restore RGB, stop
rumble, wait for released controls, reset triggers). One ordering detail moved: on an
early return, the feedback bridges are now destroyed with the controller, after the
input source and audio protection objects instead of before them. Those are separate
handles and the bridges write only to the controller, so nothing observable changes.
