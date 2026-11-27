# Betop feedback translation (T3.4)

`src/betop/BetopFeedbackTranslator.{h,cpp}` turns virtual-DualSense output into the four
KP70 rumble motors (grip L/R, trigger L/R, 0–255) sent with the `0x16` vibrate command.
It is pure: no I/O and no threads. Time comes in through `onFeedback(…, now)` and
`tick(now)`, so the same inputs at the same times always give the same frames.

The KP70 has no voice coils. Its triggers do have motorized resistance, but no safe way for the
PC to drive it live is known yet (PLAN task T1.4). Until there is, trigger effects are rendered
**by meaning** as vibration (the APEX 6 Pro approach from upstream), with one difference: each
KP70 trigger has its own motor, so left and right effects are independent. If T1.4 finds a live
resistance path, this table becomes the fallback.

## Grip motors

| Input | Grip motors |
|---|---|
| Compatible rumble (`enableBits1 & 0x01` or `enableBits3 & 0x04`) | `rumbleLeft` → grip L, `rumbleRight` → grip R, held until the next rumble update |
| Audio-haptic telemetry (`AudioHaptics`: energy/peak/transient per channel) | `HapticProcessor` (APEX 4/5 mapping, `activationThreshold = hapticThresholdPercent / 100`, capped at 0.95) → envelope with instant attack and an exponential release (τ = 40 ms). Left channel → grip L, right → grip R |
| Both | `max(rumble, audio)` per side, then `scaleRumbleStrength(…, vibrationStrengthPercent)`: linear up to 100 %, a saturating lift above it (never wraps past 255) |
| `routeRumble = false` | Both grips stay 0 |
| PCM waveform frames (`AudioHapticWaveform*`) | Ignored: nothing on the KP70 can play them. The telemetry frame carries the same audio as an envelope |

The envelope decays on its own, so the grips never get stuck on if the audio stream stops
(255 falls to 0 in about 250 ms).

## Trigger motors

Positions are the physical trigger travel from `onTriggerPositions` (0–255). DualSense
zones use the APEX 6 geometry: zone *z* starts at `(z·256 + 9) / 10`, so zones 0–9 start at
0, 26, 52, 77, 103, 128, 154, 180, 205 and 231. "Strength" is the DualSense 1–8 value.

| DualSense effect | Trigger motor on that side |
|---|---|
| Off (`0x00`), reset (`0x05`), empty zone mask | 0, after a 100 ms clear hold (see below) |
| Feedback `0x21` (incl. multi-position zones), Simple/Limited feedback `0x01`/`0x11` | Steady level `16 + 12·strength` (28–112) for the zone at the current position. Levels ramp linearly between zone centres, and fade from 0 at the edge of an active run. Silent while the trigger is below position 8 (no finger, nothing to resist) |
| Weapon `0x25`, Simple/Limited weapon `0x02`/`0x12` | Nothing while pulling through the tension zone. Crossing the end zone while pulling fires a burst of `150 + 15·(strength−1)` (150–255): 60 ms at full level, then a 40 ms linear fade. Re-arms only once the trigger is back at or below `start + 4` (at least position 8) |
| Bow `0x22` | A draw that builds linearly from 0 at the start zone to `16 + 12·draw` (28–112) at the end zone. Crossing the end fires a release burst at `150 + 15·(snap−1)`. The draw then stays slack until the trigger is released to `start + 4` |
| Vibration `0x26`, Simple vibration `0x06` | Zone level `40 + 20·strength` (60–200) at the current position, with the same ramps as Feedback. Active even when the trigger is at rest, as on a DualSense. Frequency ≥ 30 Hz: a steady buzz. Frequency below 30 Hz: on/off pulses at `min(f, 15)` Hz with a 50 % duty cycle. Frequency 0: off |
| Galloping `0x23` (freq ≤ 8 Hz, first foot < second foot) | Inside the zone range only: two beats per cycle at 160, starting at foot·(cycle/8). Each beat lasts `max(40 ms, 0.6·cycle/8)` |
| Machine `0x27` (A ≠ B, period ≥ 0.4 s) | Inside the zone range only: amplitude A for the first half of the period, then B. Amplitude *a* (0–7) gives `0` if *a* = 0, else `40 + 20·a`. The carrier frequency is rendered as for Vibration (steady at ≥ 30 Hz, otherwise pulsed) |
| Galloping/Machine the rhythm parser rejects | Falls back, via `translateAdaptiveTrigger`, to Vibration at that frequency |
| Unknown or malformed modes | 0. A guessed steady buzz would be more confusing than silence |

All trigger levels are then scaled by `triggerStrengthPercent`, using the same curve as
the grips.

### Rules shared by every effect

- **Each side is independent.** A side only changes when its enable bit is set in the
  report (`0x08` left, `0x04` right). Its plan, rhythm phase, armed state, position and
  burst are never touched by the other side.
- **Clears are held for 100 ms.** Games clear and re-set trigger effects about 16 times
  a second (upstream's APEX 6 lesson). An Off takes effect only if no effect replaces it
  within 100 ms. Re-setting an identical effect changes nothing: rhythms keep their phase,
  and a weapon that has fired does not fire again.
- **Bursts belong to the side, not to the effect.** A clear, a re-set or a different
  effect never cuts a burst that is playing.
- **Break points are detected on every position sample,** not only on ticks, so a full
  pull between two 16 ms ticks still fires. The burst starts at the next tick.
- **Rhythms survive 16 ms sampling.** The bridge writes at most every ~16 ms (about 60 Hz).
  Every on and off phase lasts at least 33 ms (pulses) or 40 ms (gallop beats), so at
  least two consecutive writes see it.
- **Rhythm phase starts when the effect is set.** It does not restart when the trigger
  enters the zone.

## Tuning knobs

User settings (`TranslatorSettings`, exposed by the Tray in T4.2):

| Setting | Range | Default | Effect |
|---|---|---|---|
| `triggerStrengthPercent` | 0–200 | 100 | Scales trigger motors; 0 silences them |
| `vibrationStrengthPercent` | 0–200 | 100 | Scales grip motors |
| `hapticThresholdPercent` | 0–95 | 12 | Audio-haptic activation threshold (soft knee) |
| `routeRumble` | bool | true | false keeps both grips at 0 |

Internal constants (top of `BetopFeedbackTranslator.cpp`). These are the ones to tune on
hardware:

| Constant | Value | What it sets |
|---|---|---|
| `kResistanceBase/Step` | 16 / 12 | Feedback and Bow draw level band (28–112) |
| `kVibrationBase/Step` | 40 / 20 | Vibration and Machine level band (60–200) |
| `kBurstBase/Step` | 150 / 15 | Weapon and Bow release burst (150–255) |
| `kBurstHold` / `kBurstRelease` | 60 / 40 ms | Burst shape |
| `kGallopLevel` | 160 | Galloping beat level (the effect has no strength field) |
| `kSteadyFromHz` | 30 Hz | Carrier at or above this → steady buzz |
| `kMaxPulseHz` | 15 Hz | Fastest on/off pulse train |
| `kMinGallopBeatMs`, `kGallopBeatSlots` | 40 ms, 0.6 | Gallop beat length |
| `kRestPosition` | 8 | Below this, resistance is silent and Weapon/Bow re-arm |
| `kRearmMargin` | 4 | Weapon/Bow re-arm at `start + 4` |
| `kClearHold` | 100 ms | How long an Off waits for a re-set |
| `kHapticReleaseMs` | 40 ms | Audio envelope release |

## Parsers reused

Native zone strengths, Weapon and Bow come from `decodeApex6TriggerEffect`, which also
validates them. Galloping and Machine come from `describePeriodicEmulation`. Simple/Limited
modes come from `translateAdaptiveTrigger`, through the decoder's Legacy result. The only
local parsing is the 3-bit zone unpacking for `0x26` below 31 Hz, which the APEX 6 decoder
turns into its own pulse-train format. The audio mapping is `HapticProcessor`, and the gain
curve is `scaleRumbleStrength`. `asb_betop_feedback` links `asb_core` for these.
