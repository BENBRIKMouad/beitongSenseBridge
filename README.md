<img src="assets/icon.svg" width="64" height="64" alt="">

# Beitong Sense Bridge 0.1.0

Beitong Sense Bridge gives BEITONG (Betop) KP70 controllers PS5 DualSense features on Windows.
Games see a virtual DualSense. The bridge plays its rumble and audio haptics on the grip motors, and
its trigger effects on the triggers. It is a fork of
[ApexSenseBridge](https://github.com/ReynArts/ApexSenseBridge) and still supports the Flydigi
APEX 4, 5 and 6 controllers it inherited.

## Supported Betop controllers

KP70 family, wired (USB) or through its 2.4 GHz dongle:

| Model | Name |
|---|---|
| BTP-KP70A | KP70 |
| BTP-KP70B | KP70 AI control flagship |
| BTP-KP70A1 | KP70 Year of the Horse limited edition |
| BTP-KP70C | KP70 6D (KP706D) |
| BTP-KP70C1 to C4 | KP70 6D special editions |

**Tested so far:** a KP70 6D (KP70C), by cable and through the dongle: buttons, sticks, grip vibration
and trigger effects played by the built-in tests. Trigger effects have not been checked in a game yet,
and no other model has been tested.

## What to expect

- **Adaptive triggers on the KP70 6D models (KP70C, C1 to C4).** DualSense trigger effects drive the
  triggers' motorized resistance: steady resistance, a wall that breaks, or kicks and buzz.
- **Trigger vibration on the other KP70 models.** There, the same effects play as vibration
  patterns on each trigger's motor.
- **No lighting or gyro.** The controller offers no safe way for a PC to use them.
- **Close Betop's apps first.** The bridge warns when Betop's own software is running, because
  it also drives the motors.
- **No online features.** Update checks, online reports and the cloud game list are switched
  off in this version. "Download the logs" still saves a local report.

## Credits and licence

Built on [ApexSenseBridge](https://github.com/ReynArts/ApexSenseBridge) by ReynArts and its
contributors, which does the hard work: the virtual DualSense, controller isolation and the
Tray app.

ApexSenseBridge's README says MIT, but its `LICENSE` file says GPL-3.0-or-later. This fork is
treated as GPL-3.0-or-later (see [LICENSE](LICENSE)) unless the upstream author confirms MIT.
See [docs/upstream/FORK.md](docs/upstream/FORK.md).

Not affiliated with or endorsed by Betop/BEITONG or Flydigi.
