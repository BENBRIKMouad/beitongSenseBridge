<img src="assets/icon.svg" width="64" height="64" alt="">

# Beitong Sense Bridge 0.1.0

Beitong Sense Bridge gives BEITONG (Betop) KP70 controllers PS5 DualSense features on Windows.
Games see a virtual DualSense. The bridge turns its rumble, trigger effects and audio haptics
into the controller's four motors (two grips, two triggers). It is a fork of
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

**Not yet hardware-validated.** Betop support is built from the protocol in Betop's own
software. No KP70 has been tested with this version yet.

## What to expect

- **Trigger effects play as trigger vibration for now.** The KP70 triggers have motorized
  resistance, but how a PC can drive it live isn't worked out yet. Until it is, this version
  plays DualSense adaptive-trigger effects as vibration patterns on each trigger's motor.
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
