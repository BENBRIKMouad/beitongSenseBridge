# Betop trigger resistance through `0x56` (design, 2026-12-19)

Status: **built** 2026-12-19 (`BetopProtocol::setTriggerEffect`, `BetopTriggerResistance`,
`FeedbackTranslator::resistance`, the link's resistance source). Checked on the pad through the whole pipeline
(see "Hardware check"); not yet tried in a game. It replaces the "Trigger motors" half of
[betop-feedback.md](betop-feedback.md) for the KP70C. Hardware facts come from
[betop-kp70.md](../protocol/betop-kp70.md) T1.4.6.

## Why

The translator renders DualSense trigger effects as vibration on the two trigger motors in `0x16`
(bytes 4–5). On the KP70C those bytes do nothing, wired or on the dongle, so today every trigger effect
is silent. The pad has motorized resistance driven live by `0x56`, and on hardware we've felt all four
of its modes:

| `0x56` type | Bytes after `side type` | What it feels like |
|---|---|---|
| None (0) | — | Clears the effect |
| Race (1) | `start strength` | Steady resistance from a start point |
| Gun (2) | `start strength start_strength freq` | Trigger vibration: kicks at low freq, a buzz at high freq |
| Shot (3) | `start strength range` | A wall, then a break ("sniper trigger") |
| Follow (4) | `start strength threshold freq 0 flag` | The trigger copies the grip vibration |

The effect expires after a few seconds unless it is re-sent; 500 ms keeps it alive. Nothing persists
across power-off. The pad does the position work itself, so the bridge no longer needs trigger travel
to shape these effects.

## Scope

- **KP70C family only** (`Family::Kp70c`: KP70C and C1–C4, wired and dongle). The older KP70 family keeps
  today's `0x16` rendering until someone tests `0x56` on one.
- Grip vibration stays exactly as it is.
- Follow and the `0x76` shoulder feedback are **not** in this step (see "Later").

## Betop's own presets (the guide)

Betop's app (`kp70c.js` `config_adapt_mt`, defaults at lines 1104–1154; the user's screenshots of the
trigger page match) defines every KP70C trigger preset with the same three modes and the same field order
as `0x56`. Profile `mt_type` 0/1/2 is wire type 1/2/3. The app stores presets in the profile (a flash
write, which we never do); the bridge sends the same numbers live with `0x56` instead. All values are
1–100 sliders in the app.

| App preset | `0x56` type | start | strength | 3rd / 4th field |
|---|---|---|---|---|
| Heavy-Duty Truck | Race | 0 | 70 | — |
| Formula Kart | Race | 0 | 30 | — |
| Sports Car | Race | 27 | 12 | — |
| Trigger Lock | Race | 32 | 100 | — |
| Archery | Gun | 0 | 38 | start force 20, freq 70 |
| Broadsword | Gun | 0 | 1 | start force 52, freq 1 |
| Machine Gun | Gun | 0 | 20 | start force 1, freq 6 |
| Charge Shot | Gun | 0 | 1 | start force 1, freq 50 |
| **Vibration** | **Gun** | 0 | **90** | start force 5, **freq 87** |
| Punch | Shot | 50 | 1 | range 60 |
| Club | Shot | 5 | 55 | range 55 |
| Pistol | Shot | 0 | 20 | range 0 |
| Sniper | Shot | 20 | 75 | range 16 |

Field names in the app: Gun = Vibration Start Position, Vibration Intensity, Vibration Start Force,
Frequency ("higher = faster vibration"); Shot = Break Point, Breakthrough Resistance, Break Travel.
Each Gun/Shot preset also has `start_data` ("Output From Vibration Start / Break Point", which makes the
trigger report a press when the effect starts). That changes input, not feel, so the bridge leaves it at 0.
"Sync Triggers With Grip Vibration" is the profile's `sync_motor`; the live equivalent is Follow.

**So Gun is Betop's trigger vibration.** A low freq gives kicks (Machine Gun 6), a high freq gives a
buzz (Vibration 87). Our earlier Gun test used freq 20, which is why it felt like kicks.

## Mapping

Positions: DualSense zone geometry as now (zone *z* starts at `(z·256 + 9) / 10`), converted to the
`0x56` 0–100 scale with `start = round(position · 100 / 255)`. Strengths: DualSense 1–8 map linearly onto
Betop's slider range, `s · 100 / 8` rounded (13…100), then scaled by `triggerStrengthPercent` and clamped
to 1–100, the range Betop's own presets use (Trigger Lock 100, Vibration 90, Sniper 75).

| DualSense effect | `0x56` | Parameters (modelled on) |
|---|---|---|
| Off `0x00`, reset `0x05`, empty zone mask | None | after the existing 100 ms clear hold |
| Feedback `0x21` (incl. multi-position), Simple/Limited feedback `0x01`/`0x11` | Race | start = first active zone, strength = strongest active zone (Heavy Truck … Trigger Lock) |
| Weapon `0x25`, Simple/Limited weapon `0x02`/`0x12` | Shot | start = start zone, strength, range = end − start in % (Pistol, Sniper, Club) |
| Bow `0x22` | Shot | start, strength = draw strength, range = end − start (Punch: a long break travel) |
| Vibration `0x26`, Simple vibration `0x06` | Gun | start = first active zone, intensity = amplitude, start force 5, freq from the DualSense Hz (Vibration preset) |
| Machine `0x27` | Gun | start = first zone, intensity = level A, start force 1, freq from Hz (Machine Gun) |
| Galloping `0x23` | Gun | start = first zone, intensity 50, start force 1, freq from the cycle rate (Machine Gun) |
| Unknown or malformed | None | silence beats a guess |

**Frequency.** Measured by recording (protocol spec, "Gun is trigger vibration"): Betop's freq value is close to Hz,
about 2–4 Hz above it between 10 and 45. So `freq = clamp(round(Hz) − 3, 1, 100)`. Kicks up to about 20 Hz,
a buzz from about 30 Hz. The top end (70–100) can't be measured with a phone or webcam; it is assumed to follow the same line.

## Sending

- **The translator stays pure.** `tick(now)` returns a `FeedbackFrame`: the existing grip levels plus one
  `TriggerCommand` per side (type and parameters). `MotorFrame` keeps working for the KP70 family.
- **Protocol.** Add `Command::SetTriggerEffect = 0x56` and a typed encoder `setTriggerEffect(side, effect)`.
  It refuses Multiple (5), values outside Betop's 1–100 slider ranges (start 0–100), and any
  non-zero trailing byte (`start_data` stays 0). This mirrors `tools/betop_probe.py`. Golden encode cases go into
  `tests/data/betop_golden.json`.
- **Link writer.** A changed trigger command goes out on the next write slot; Race, Gun and Shot are
  then re-sent every 500 ms per side. An unchanged command is not re-sent sooner, so the game's 16 Hz
  clear/re-set churn costs nothing. None is sent twice, then stops. That's about 4 extra writes a
  second, well inside the 16 ms write spacing.
- **0x16 trigger bytes** are always 0 on the KP70C. `setTriggerMotorOverride` (the old trigger-motor
  test hook) returns false there, since it can't do anything.

## Safety

- Start of feedback: None to both sides, then normal frames.
- Stop, `resetTriggers`, writer failure, process exit and the existing stop guard: None to both
  sides (twice), next to the zero vibrate. Even if that send is missed, the effect dies by itself in a
  few seconds, because nothing re-sends it.
- Only None, Race, Gun and Shot can be encoded in this step. Follow goes in with its own step.
  `0x76` stays unencodable.

## Tests (written first)

1. Protocol: encoder bytes for every type, refusals, golden cases, `0x56` allowed and still never forbidden.
2. Translator: one case per row of the mapping table, plus the clear hold, side independence and strength
   scaling, with time passed in as now.
3. Link with a fake transport: send on change, 500 ms refresh, no duplicate within the window, None twice
   then silence, writes still ≥ 16 ms apart.
4. Controller: None to both sides at start, stop and failure; the KP70 family still gets the old frames.

## Hardware check (2026-12-19, KP70C on the dongle)

`BeitongSenseBridge test-trigger` sends a DualSense effect through the full pipeline (translator, mapping,
writer). Felt by the user:

| Run | `0x56` sent | Felt |
|---|---|---|
| `--side rt --mode resistance --level 4` | Race | steady resistance, as expected |
| `--side rt --mode weapon --level 4` | Shot | a wall, then a break, as expected |
| `--side rt --mode vibration --level 4` | Gun, freq 100 (130 Hz test effect) | a buzz, as expected |
| `--side rt --mode machinegun` | Gun, freq 8 (11 shots/s) | kicks; stronger at `--level 3`/`4` (intensity 75/100), which the user preferred to level 2 (50) |
| `--side lt --mode bow --level 4` | Shot | as expected |

Each trigger was normal again after the run. The first machinegun run felt like a buzz, because the test sent its generic
130 Hz vibration for every rapid-fire preset. It now uses the preset's fire rate (`769c23f`). No mapping change was
needed: a game chooses the strength, and the trigger-strength setting scales it.

## Later

- **Follow** for DualSense Vibration, as an option: the trigger buzzes with the grips instead of kicking.
- **Shoulder feedback** (`0x76 01`) as an opt-in extra. DualSense has nothing to map from, so it would
  follow the grip rumble or the trigger effect.
