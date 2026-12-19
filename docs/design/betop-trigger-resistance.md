# Betop trigger resistance through `0x56` (design, 2026-12-19)

Status: **proposal**, not built. It replaces the "Trigger motors" half of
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
| Gun (2) | `start strength start_strength freq` | Repeated kicks |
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

## Mapping

Positions: DualSense zone geometry as now (zone *z* starts at `(z·256 + 9) / 10`), converted to the
`0x56` 0–100 scale with `start = round(position · 100 / 255)`. Strengths: DualSense 1–8 map linearly to
`10 + (s − 1) · 60 / 7`, which gives 10, 19, 27, 36, 44, 53, 61 and 70. They are then scaled by
`triggerStrengthPercent` and clamped to 1–70. On hardware, 20 felt light and 30 clearly firm.

| DualSense effect | `0x56` | Parameters |
|---|---|---|
| Off `0x00`, reset `0x05`, empty zone mask | None | after the existing 100 ms clear hold |
| Feedback `0x21` (incl. multi-position), Simple/Limited feedback `0x01`/`0x11` | Race | start = first active zone, strength = strongest active zone |
| Weapon `0x25`, Simple/Limited weapon `0x02`/`0x12` | Shot | start = start zone, strength, range = end − start (0–60, *tune*) |
| Bow `0x22` | Shot | start, strength = draw strength, range = end − start (*tune*) |
| Vibration `0x26`, Simple vibration `0x06` | Gun | start = first active zone, strength = amplitude, start_strength = same, freq = min(f, 99) (*tune*) |
| Galloping `0x23`, Machine `0x27` | Gun | start = first zone, strength = level A or 5, freq = min(f, 99) |
| Unknown or malformed | None | same rule as today: silence beats a guess |

The rows marked *tune* use parameters whose exact meaning we haven't measured (`range`,
`start_strength`, `freq`). They need one hardware pass with a game or the Tray's effect tester.

## Sending

- **The translator stays pure.** `tick(now)` returns a `FeedbackFrame`: the existing grip levels plus one
  `TriggerCommand` per side (type and parameters). `MotorFrame` keeps working for the KP70 family.
- **Protocol.** Add `Command::SetTriggerEffect = 0x56` and a typed encoder `setTriggerEffect(side, effect)`.
  It refuses Multiple (5), strength outside 1–70 (Follow 1–100), the probe's other ranges, and any
  non-zero trailing byte. This mirrors `tools/betop_probe.py`. Golden encode cases go into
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

## Later

- **Follow** for DualSense Vibration, as an option: the trigger buzzes with the grips instead of kicking.
- **Shoulder feedback** (`0x76 01`) as an opt-in extra. DualSense has nothing to map from, so it would
  follow the grip rumble or the trigger effect.
