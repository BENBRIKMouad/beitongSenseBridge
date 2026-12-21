# Beitong Sense Bridge extension for Playnite

This extension detects games that have a verified DualSense profile. It waits until the controller is
fully isolated and the virtual DualSense is ready before it lets Playnite start the game, then restores
the controller when the game closes.

Unknown games, and games you disable, use the controller directly through XInput and start no
Beitong Sense Bridge process.

## Use

1. Install `BeitongSenseBridge-Setup.exe`, then restart Windows if the installer asks for it.
2. Start a recognized game as usual from Playnite Desktop or Fullscreen: the profile is selected
   automatically.
3. To force a profile or turn the bridge off, right-click the game in Playnite Desktop and open
   `Beitong Sense Bridge`.

After a normal installation the engine's path is read from `HKLM\Software\BeitongSenseBridge`. For a
portable version or a custom location, select `BeitongSenseBridge.exe` in the extension settings; that
path takes priority. The old XInput index is kept only to migrate an existing configuration.

During a DualSense profile, every stick, button, trigger and direction goes through the bridge, and
HidHide keeps the game from seeing the physical interfaces. If the isolation or the full input proxy
fails, the game start is cancelled.

The Tray and the Playnite extension never end or replace each other's sessions. Use only one of them to
automate a given game, to avoid duplicate notifications and ambiguous start and stop events.

If Flydigi Space Station is installed, its verified mapping service stays allowed through HidHide. Assign
the rear buttons M1 to M4 in Space Station to standard buttons or to keyboard or mouse input; a standard
virtual DualSense can't expose them as four separate buttons.

When the game closes, the extension first neutralizes the virtual DualSense, and the engine waits until
the controls are released before it makes the physical controller visible again. A four-second window also
blocks a false second start of the same game caused by a leftover `A/Cross` press in Fullscreen mode.

The Spider-Man 2 profile adds only the verified touchpad gestures. It changes no game setting and works
when Steam is already open.

The touchpad profiles are Spider-Man 2, Miles Morales, Ghost of Tsushima, Warframe, Death Stranding 2 and
Alan Wake 2. An unknown game gets no synthetic swipe: `View` stays the plain touchpad click. The Warframe
profile assumes the default Xbox layout; keep it off if you remapped the game's buttons.

In Death Stranding 2, `View/Back` clicks the right half of the touchpad and passes a hold through without
delay, for Likes, communication and changing the icon. `LB + Menu` clicks the left half for photo mode;
the combination stays consumed until both buttons are released. `LB` and `Menu` alone are unchanged. The
profile assumes the default controls and still has to be checked in the game.

In Spider-Man 2, a long press on D-pad up opens the camera with a swipe up, and the next long press puts
it away with a swipe down. A short press on D-pad up is unchanged.

Detection compares a normalized form of the Playnite title, then the name of the install folder. A manual
override always takes priority. `Disabled` is remembered; `Automatic` removes the override. You can also
turn detection off entirely in the extension settings.

## Vibration strength

Grip vibration goes from 0 to 200%, with 100% as the default. Above 100%, the engine only boosts
conventional vibration, up to the motor command limit of 255. On an APEX 6 the setting stays capped at
100%. The haptic threshold and the trigger resistance are separate, and the boost does not bring back
audio removed by the threshold. On APEX controllers the intensity saved in Space Station still affects
the result. Start with a modest increase, and restart the session to apply it.

## Build

The project targets .NET Framework 4.6.2 and Playnite SDK 6.16. From the repository root:

```powershell
.\scripts\build-playnite-extension.ps1
```

The script uses the local Playnite installation when there is one. On a clean CI machine it downloads and
verifies the pinned official PlayniteSDK NuGet package, then creates the `.pext` package that Playnite's
official ZIP installer accepts.
