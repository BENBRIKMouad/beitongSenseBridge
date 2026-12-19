# KP70 protocol captures (task T1.3)

These files come from `tools/betop_probe.py`, run by a person who has the controller.
Each capture is named `<model>-<wired|dongle>-<YYYYMMDD-HHMMSS>.txt`, for example
`KP70C-dongle-20261201-193000.txt`. It holds the readable log, then a `=== JSON ===` block
with the same data in machine-readable form.

The probe can't send the flash or pairing commands (`0x13`, `0x23`, `0x33`, `0x31`, `0x32`,
`0x27`, `0x37` and the profile writes). They're blocked in code before any write. It only
sends info requests, vibration, the `0x36` function reset and, if you ask for it, the
factory test mode `0x17`.

## What you need

- Windows 10 or 11, Python 3.14 (`py -3.14 --version`).
- The controller(s): **KP70** (PID `512F`, dongle `5130`) and/or **KP70 6D / KP70C**
  (PID `5173`, dongle `5174`). Other KP70 editions also work: the probe prints their model.
- A USB data cable and the 2.4 GHz dongle.

## One-time setup

Open PowerShell in the repository folder:

```powershell
py -3.14 -m venv tools\.venv
tools\.venv\Scripts\python.exe -m pip install -r tools\requirements.txt
```

(`pip install hidapi` into any Python 3.14 also works. The venv keeps it out of your global
Python.)

## Before every session

1. **Close Betop's software.** It holds the device and sends its own vibration packets.
   Quit it from the tray, then check in Task Manager that none of these are running:
   `betopgame.exe`, `aipan70.exe`, `newAIPan.exe`, `BetopFirmwareExt.exe`. End them if they are.
2. Close games and anything else that uses the controller (Steam Big Picture, DS4Windows, ...).
3. Put the pad in its normal PC / XInput mode.

## Run the captures

Do this for **each model** you have, once **wired** and once **with the dongle**: KP70 wired,
KP70 dongle, KP70C wired, KP70C dongle. Connect only one pad at a time.

1. Connect the pad (USB cable, or plug in the dongle and turn the pad on).
2. Check that the probe sees it:
   ```powershell
   tools\.venv\Scripts\python.exe tools\betop_probe.py list
   ```
   You should see one or more `#N ... KP70C wired` (or `dongle`) lines. If the probe finds
   several interfaces, it picks the vendor one (usage page `00FF`, usage `0003`) by itself.
3. Run the capture. It takes about a minute, and you have to move the pad during it:
   ```powershell
   tools\.venv\Scripts\python.exe tools\betop_probe.py capture --test-mode
   ```
4. Follow the prompts. During the **read** phase (30 s, after a 3-2-1 countdown), do this
   slowly and in this order:
   - **Left stick**: push it fully up, down, left and right, then turn two full circles.
     Click it (L3). Then do the same with the **right stick** (R3).
   - **Triggers**: pull **LT** slowly from rest to fully pressed over about 2 s, hold for
     1 s, and let it go slowly. Then do the same with **RT**.
   - **Buttons**, one at a time, about half a second each: A, B, X, Y, LB, RB, View/Back,
     Menu/Start, Home/Betop logo, Share/screenshot (if present), the D-pad's 4 directions,
     then the back buttons **M1, M2, M3, M4, M5, M6**.
   - **Touch the sticks' tops** without moving them (the 6D has touch-sensing sticks).
   - **Motion**: lay the pad flat for 2 s, then tilt it forward and back, roll it left and
     right, turn it like a steering wheel and shake it gently.
   - During the **rate** phase (5 s) the grips buzz softly. Just hold the pad.
   - During the **test-mode read** (15 s), repeat the **motion** steps above (lay it flat,
     tilt, roll, turn, shake). This phase is where gyro and accelerometer data should show up.
5. **After a `--test-mode` capture, unplug the USB cable (wired) or turn the pad off and on
   again (dongle).** The pad has no "leave test mode" command that's safe to send. Betop's
   own app simply disconnects, too.
6. The file is written to `docs\protocol\captures\`. The last log line gives its name.

If you only want a quick capture without test mode, leave out `--test-mode`. You can
re-run any phase on its own:

```powershell
tools\.venv\Scripts\python.exe tools\betop_probe.py info
tools\.venv\Scripts\python.exe tools\betop_probe.py rumble                 # each motor, then all
tools\.venv\Scripts\python.exe tools\betop_probe.py rumble --motor trigL --level 200 --ms 800
tools\.venv\Scripts\python.exe tools\betop_probe.py read --seconds 20
tools\.venv\Scripts\python.exe tools\betop_probe.py rate --rate-seconds 5
```

Add `--json` for machine-readable output, `--device N` to pick an interface from `list`,
and `--dry-run` to see the bytes without touching any device.

## Rumble check (please write down what you feel)

Run `betop_probe.py rumble`. It drives **grip left, grip right, trigger left,
trigger right**, then **all four**, 1 s each. Note which motor actually moved at each step.
That confirms the `02 16 gripL gripR trigL trigR` byte order. If nothing moves, try:

```powershell
tools\.venv\Scripts\python.exe tools\betop_probe.py rumble --ping
tools\.venv\Scripts\python.exe tools\betop_probe.py rumble --write-mode feature
```

and say which variant worked. The motors always stop at the end, and on Ctrl+C. If a motor
ever keeps running, unplug the pad and report it.

## Trigger resistance (`trigger`)

`betop_probe.py trigger` sends one live trigger effect (`0x56`), holds it while you press the
trigger, then clears both triggers. It refuses to send if another program talks to the pad
during a short idle check. Only type None and Race are allowed, Race strength 1–70, start 0–100.

```powershell
tools\.venv\Scripts\python.exe tools\betop_probe.py trigger --side right --effect race --strength 20
tools\.venv\Scripts\python.exe tools\betop_probe.py trigger --side right --effect race --start 60 --strength 20 --refresh-ms 500 --hold-s 15
```

An effect fades after a few seconds unless it is re-sent, so use `--refresh-ms 500` for longer
holds. Power-cycle the pad afterwards and check the trigger feels normal. Results so far:
`docs/protocol/betop-kp70.md`, T1.4.6.

## Troubleshooting

- `no known KP70 interface found`: Betop's app is still running, the pad is in Switch or
  another mode, or the cable is charge-only. Run `list` and send its output.
- `open failed` or an access error: another program holds the device. Close it, or reboot.
- A write error at the start of `info`: re-run with `--packet-len 64`, then with
  `--packet-len 65`, and send all outputs.

## What to send back

The `docs/protocol/captures/*.txt` files, plus a short note with:
- which motor you felt at each rumble step,
- whether the pad's LEDs or mode changed during or after test mode,
- anything odd, such as the pad disconnecting, the Betop app showing a firmware prompt, or
  a motor that didn't stop.
