# Rebrand: ApexSenseBridge to Beitong Sense Bridge (T4.3)

Goal: this fork installs and runs side by side with a real ApexSenseBridge (ASB) install,
never contacts ReynArts' infrastructure, and carries its own identity.

- Product name: **Beitong Sense Bridge** (shown to people).
- Identifier form: **`BeitongSenseBridge`** (files, registry, kernel objects, setup product
  name). Short form: `BSB`.
- Version: **0.1.0**.

## Decisions

- **Source folders, C# namespaces and class names keep their upstream names**
  (`ApexSenseBridgeTray/`, `ApexSenseBridgeUpdater/`, `playnite/ApexSenseBridge/`,
  `namespace ApexSenseBridgeTray`, `ApexSenseBridge.Common`, the Playnite `ApexSenseBridge`
  plugin class). Like the C++ namespace `asb`, they are internal; renaming them would touch
  every file, break the scripted Tray tests that load types by name, and collide with the
  parallel Wave 4 work in the Tray. Embedded resource names follow `RootNamespace`, so they
  stay too (`ApexSenseBridgeTray.Resources.Languages.*`).
- **Test executables keep their `ApexSenseBridge*Tests` names**, and the Tray test project
  stays `ApexSenseBridgeTray.LearningTests`. They never ship.
- **Engine-to-Tray output prefixes stay as they are** (`ASB_READY|` and the `ASB_*` compile
  definitions). They are a private protocol between two binaries that always ship together;
  both sides keep the same prefix.
- **Display vs identifier.** People-facing text (Tray language files, window titles, tray
  tooltip, installer wizard and shortcuts, Control Panel window) says "Beitong Sense Bridge".
  Machine-checked names (executables, setup `ProductName`, version resources, registry keys,
  CLI usage lines) use `BeitongSenseBridge`.
- **Network features are switched off, not repointed.** The fork has no release repository or
  relay yet. `shared/NetworkFeatures.cs` holds one off switch and one empty URL constant per
  feature; a feature runs only when both are set, and the UI hides its entry while it is off.
  Workflows that publish or call home run only when a `BSB_*` repository variable is `true`.

## Inventory

"Old" is the upstream value. Paths are relative to the repo root.

### Network

| Thing | Where | Old | New | Done |
|---|---|---|---|---|
| Tray update checker | `ApexSenseBridgeTray/Services/UpdateCheckerService.cs`, `App.xaml.cs` (startup check, tray menu "Check for Updates"), `GameListWindow` and `MainWindow` Check buttons | `api.github.com/repos/ReynArts/ApexSenseBridge/releases/latest`, releases page | `NetworkFeatures.UpdateCheckEnabled = false`, `UpdateCheckUrl = ""`, `ReleasesPageUrl = ""`; entries hidden; `CheckForUpdatesAsync` returns before any request | yes |
| Anonymous version statistics | `UpdateCheckerService.RequestLatestAsync`, `TraySettings.SendVersionStats`, settings tile `TileSettingVersionStats`; Playnite `UpdateManager.RequestLatestAsync`, `SendVersionStats` checkbox | `asb-reports.reynarts.workers.dev/v1/latest` with `X-ASB-Install` ID | `VersionStatsEnabled = false`, `VersionStatsUrl = ""`; toggle hidden (Tray and Playnite) | yes |
| Report relay (anonymous send) | `Services/ReportRelayClient.cs`, `BugReportWindow` "Send anonymously" | `asb-reports.reynarts.workers.dev/v1/report` | `ReportRelayEnabled = false`, `ReportRelayUrl = ""`; button hidden; client is transport only | yes |
| Issue tracker (Continue on GitHub) | `BugReportWindow.xaml.cs` | `github.com/ReynArts/ApexSenseBridge/issues/new` | `IssueTrackerEnabled = false`, `IssueTrackerUrl = ""`; button hidden | yes |
| Report chooser | `ReportChooserWindow` | Bug / Feature / Game / Download the logs | only "Download the logs" while no online channel exists (local ZIP export keeps working) | yes |
| Cloud game list refresh | `Services/CloudGameListService.FetchLatestFromCloudAsync`, `App.xaml.cs` startup, `MainWindow` Sync button | `raw.githubusercontent.com/ReynArts/...`, `cdn.jsdelivr.net/gh/ReynArts/...` | `CloudGameListEnabled = false`, `CloudGameListUrl = ""`; returns `false` at once; embedded list or cache is used | yes |
| Donation link | `GameListWindow` Support button, first-run hint, gamepad Menu shortcut | `ko-fi.com/reynarts97` | `SupportLinkEnabled = false`, `SupportLinkUrl = ""`; button, hint and HUD hidden | yes |
| Release download trust | `shared/ReleaseSecurity.cs` (`IsExpectedSetupAsset`, `IsGithubReleaseDownloadUrl`, used by Tray, Playnite, `UpdatePackage`) | path prefix `/ReynArts/ApexSenseBridge/releases/download/` | `NetworkFeatures.ReleaseRepository = ""`: no download is trusted until set | yes |
| Playnite update manager | `playnite/ApexSenseBridge/UpdateManager.cs`, `ApexSenseBridge.cs` (startup check), settings "Mises à jour" section | GitHub API + relay | gated on `NetworkFeatures.UpdateCheckAvailable`; section hidden | yes |
| Script updater | `scripts/update-app.ps1` | `ReynArts/ApexSenseBridge` GitHub API | `$repo = ""`: exits before any request | yes |
| Games list user agent | `scripts/update_pcgw_list.py` | UA with upstream URL | `BeitongSenseBridge-GameList/1.0` | yes |
| Release workflow (build, SignPath signing, GitHub release) | `.github/workflows/release.yml` | runs on tag push | job runs only if repo variable `BSB_RELEASE_WORKFLOW == 'true'` | yes |
| Issue automation workflows | `.github/workflows/issue-labels.yml`, `release-issue-followup.yml` | run on issues / releases | only if `BSB_ISSUE_AUTOMATION == 'true'` | yes |
| Games list update workflow | `.github/workflows/update-games-list.yml` | weekly schedule, commits to the repo | only if `BSB_GAMES_LIST_UPDATE == 'true'` | yes |
| SignPath configuration | `signpath/*.xml`, `scripts/*signpath*.ps1` | upstream SignPath project slugs come from repo variables | file names renamed; no SignPath call runs while the release workflow is off | yes |

### Side-by-side identity

| Thing | Where | Old | New | Done |
|---|---|---|---|---|
| Installer AppId | `installer/BeitongSenseBridge.iss`; updater uninstall key in `ApexSenseBridgeUpdater/InstallRegistry.cs` | `{5F8B1901-93E1-41E2-96B4-F1B278A5A630}` | `{9FAF9A88-A26F-4D12-B126-4044A70EBAC9}` | yes |
| Install directory | `.iss` `DefaultDirName`; `shared/InstallLocator.cs` fallback | `{autopf}\ApexSenseBridge` | `{autopf}\BeitongSenseBridge` | yes |
| Start menu group | `.iss` `DefaultGroupName` | `ApexSenseBridge` | `BeitongSenseBridge` | yes |
| Product registry key (HKLM) | `.iss` `[Registry]` and Pascal code, `shared/InstallLocator.cs`, `shared/UpdatePackage.cs`, `ApexSenseBridgeUpdater/InstallRegistry.cs`, `Services/DiagnosticReportService.cs`, `src/control/ControlPanel.cpp`, `scripts/update-app.ps1`, `scripts/Collect-Apex4-Diagnostics.ps1` | `SOFTWARE\ApexSenseBridge` | `SOFTWARE\BeitongSenseBridge` | yes |
| Recovery keys (HKCU) | `src/platform/PhysicalControllerIsolation.h` | `Software\ApexSenseBridge\PhysicalControllerIsolation`, `...\DeferredApexRestore` | `Software\BeitongSenseBridge\...` | yes |
| RunOnce recovery value | `src/platform/windows/WindowsPhysicalControllerIsolation.cpp`, `.iss` | `!ApexSenseBridgeRestoreControllerVisibility` | `!BeitongSenseBridgeRestoreControllerVisibility` | yes |
| Autostart (Run) value | `.iss` `startwithwindows` task | `ApexSenseBridgeTray` | `BeitongSenseBridgeTray` | yes |
| HidHide ownership proof | `.iss` `HidHideOwnerProof` (stored under the product key) | `ApexSenseBridge\|01E0AB21-...\|1.5.230` | `BeitongSenseBridge\|01E0AB21-...\|1.5.230` | yes |
| Per-user data folder | Tray `AppLog`, `CoverCacheService`, `TraySettings`, `ControllerTestWindow`, `CloudGameListService` cache, `ExecutableLearningService`; engine `LightbarBridge` (LED backup), `WindowsVirtualDualSense` (VIIPER files); `ControlPanel` "open logs"; `.iss` user-data removal | `%LocalAppData%\ApexSenseBridge` | `%LocalAppData%\BeitongSenseBridge` | yes |
| Per-machine data folder | `ApexSenseBridgeUpdater/Program.cs` (update log, staging), `.iss` (USBip log, uninstall cleanup) | `%ProgramData%\ApexSenseBridge` | `%ProgramData%\BeitongSenseBridge` | yes |
| Setup temp folder | `.iss` `{tmp}\ApexSenseBridge` | `ApexSenseBridge` | `BeitongSenseBridge` | yes |
| Session kernel objects | `src/platform/SessionControl.cpp`, `src/platform/windows/WindowsSessionControl.cpp`, `shared/BridgeSession.cs`, Tray `EngineSessionManager`, `ControllerTestService`, updater `SessionGuard` | `Local\ApexSenseBridge.Session.<token>.*`, `Local\ApexSenseBridge.ActiveSession.{Info,Owner,Stop,Stopped}.v1`, `Local\ApexSenseBridge.GyroDiagnostic.Info.v1` | `Local\BeitongSenseBridge.*` (same suffixes) | yes |
| Tray single-instance mutex and show event | `ApexSenseBridgeTray/App.xaml.cs` | `Global\ApexSenseBridgeTrayMutex`, `Local\ApexSenseBridge.Tray.ShowDashboard.v1` | `Global\BeitongSenseBridgeTrayMutex`, `Local\BeitongSenseBridge.Tray.ShowDashboard.v1` | yes |
| Updater mutex | `ApexSenseBridgeUpdater/Program.cs` | `Global\ApexSenseBridge.Updater.v1` | `Global\BeitongSenseBridge.Updater.v1` | yes |
| Control Panel window class | `src/control/ControlPanel.cpp` | `ApexSenseBridge.ControlPanel` | `BeitongSenseBridge.ControlPanel` | yes |
| Playnite extension Id and plugin GUID | `playnite/ApexSenseBridge/extension.yaml`, plugin `Id`, `.iss` `ExtensionId` and ExtensionsData cleanup | `ApexSenseBridge_e41b1737-6753-4b59-bc65-4fdd6a7df7f4` | `BeitongSenseBridge_8e5cecb9-2b9f-46cb-83eb-694f254d4207` | yes |
| Playnite extension name | `extension.yaml` `Name` | `ApexSenseBridge` | `Beitong Sense Bridge` | yes |
| Playnite notification id | `ApexSenseBridge.cs` | `ApexSenseBridge_UpdateAvailable` | `BeitongSenseBridge_UpdateAvailable` | yes |
| Assembly GUID | `playnite/ApexSenseBridge/Properties/AssemblyInfo.cs` (Tray and updater have none) | `e41b1737-...` | `8e5cecb9-2b9f-46cb-83eb-694f254d4207` | yes |
| HidHide application registration | `WindowsPhysicalControllerIsolation.cpp` whitelists `GetModuleFileNameW` of the running engine | upstream exe path | follows the new exe and install dir automatically; nothing hard-coded | yes (no change needed) |
| Scheduled tasks | none in the tree | - | - | n/a |
| Named pipes | none (sessions use events and file mappings) | - | - | n/a |

### Names

| Thing | Where | Old | New | Done |
|---|---|---|---|---|
| CMake project and engine target | `CMakeLists.txt` | `project(ApexSenseBridge ...)`, `ApexSenseBridge.exe`, `ApexSenseBridgeControl.exe` | `project(BeitongSenseBridge ...)`, `BeitongSenseBridge.exe`, `BeitongSenseBridgeControl.exe` | yes |
| Version resource | `src/platform/windows/ApexSenseBridge.rc` | file name, `CompanyName`, `FileDescription`, `ProductName` | `src/platform/windows/BeitongSenseBridge.rc`, `BeitongSenseBridge` strings | yes |
| Tray executable | `ApexSenseBridgeTray.csproj` `AssemblyName`, pack URIs (`/ApexSenseBridgeTray;component/...`) | `ApexSenseBridgeTray.exe` | `BeitongSenseBridgeTray.exe`, `/BeitongSenseBridgeTray;component/...` | yes |
| Updater executable | `ApexSenseBridgeUpdater.csproj`, `TraySettings.UpdaterFileName`, Playnite `UpdateManager` | `ApexSenseBridgeUpdater.exe` | `BeitongSenseBridgeUpdater.exe` | yes |
| Playnite DLL | Playnite `.csproj` `AssemblyName`, `extension.yaml` `Module`, `.iss`, SignPath | `ApexSenseBridge.dll` | `BeitongSenseBridge.dll` | yes |
| Installer and package outputs | `.iss` `OutputBaseFilename`, `scripts/build-*.ps1`, `shared/ReleaseSecurity.cs`, `shared/UpdatePackage.cs`, `signpath/*.xml` | `ApexSenseBridge-Setup.exe`, `-Update.zip`, `-Playnite-<v>.pext`, `-Portable.zip`, `-Uninstaller.exe` | `BeitongSenseBridge-*` | yes |
| Installer script | `installer/ApexSenseBridge.iss` | file name, `AppName`, messages, shortcuts | `installer/BeitongSenseBridge.iss`; wizard and shortcuts say "Beitong Sense Bridge"; setup `ProductName` stays the identifier | yes |
| Portable launcher and readme | `portable/` | `Start-ApexSenseBridge.cmd`, texts | `Start-BeitongSenseBridge.cmd`, texts | yes |
| Window titles, tray tooltip, message captions | Tray XAML and code-behind, `ControlPanel.cpp` | `ApexSenseBridge` | `Beitong Sense Bridge` | yes |
| Tray language files | `ApexSenseBridgeTray/Resources/Languages/*.json` | product name `ApexSenseBridge` | `Beitong Sense Bridge` (executable names in identifier form); only the name changes in non-English files | yes |
| Assembly metadata | Tray, updater, Playnite `AssemblyInfo.cs` | company `ReynArts` / `ApexSenseBridge contributors`, product `ApexSenseBridge` | `Beitong Sense Bridge contributors`, product `BeitongSenseBridge` | yes |
| CLI text and usage lines | `src/cli/*.cpp`, `src/devices/ControllerSelection.cpp`, `src/platform/CompetingHapticsEngines.cpp`, isolation errors | `ApexSenseBridge ...` | `BeitongSenseBridge ...` | yes |
| HTTP user agents | Tray, Playnite | `ApexSenseBridgeTray/1.0`, `ApexSenseBridge-PlaynitePlugin` | `BeitongSenseBridgeTray/1.0`, `BeitongSenseBridge-PlaynitePlugin` | yes |
| Temp file names | Tray update, latency test, diagnostics ZIP, portable driver stage | `ApexSenseBridge-*` | `BeitongSenseBridge-*` | yes |
| Process names stopped by tools | updater `ProcessControl`, `.iss` `[UninstallRun]`, build scripts | `ApexSenseBridge*.exe` | `BeitongSenseBridge*.exe` (an ASB install is never stopped by BSB) | yes |

### Version and licence

| Thing | Where | Old | New | Done |
|---|---|---|---|---|
| Version | CMake, `.rc`, CLI fallback, Tray `MainWindow` and update fallback, Tray / updater / Playnite `AssemblyInfo`, `.iss`, `extension.yaml`, `update-app.ps1`, README, CHANGELOG | `1.1.0` | `0.1.0` | yes |
| Version contract | `scripts/verify-version-consistency.ps1` | `ApexSenseBridge` file names and `# ApexSenseBridge <v>` README heading | new file names, `# Beitong Sense Bridge <v>` heading | yes |
| Licence claim | README, `docs/PLAN.md` intro | upstream README said MIT | README states GPL-3.0-or-later per `LICENSE`, with the FORK.md note; `LICENSE` unchanged | yes |

## Side-by-side notes

- Both products can be installed together: different AppId, install folder, registry keys,
  data folders, kernel object names, Playnite extension and autostart value.
- Running both at the same time is still a bad idea: they share HidHide (one system-wide
  whitelist and hidden-device list) and the physical controllers. Each restores its own
  snapshot, but two bridges fighting over the same pad is not supported. Their session
  locks no longer see each other, so nothing stops a user from trying.
- HidHide installed by one product is not owned by the other: the second installer sees it
  present and records `OwnsHidHide = 0`, so its uninstaller never offers to remove it.
- Follow-up worth doing: add ApexSenseBridge's executables to the competing-engine warning
  (`src/platform/CompetingHapticsEngines.cpp`), so a session warns when ASB is running.

## What still says ApexSenseBridge, and why

- **Internal names** (see Decisions): source folders `ApexSenseBridgeTray/`,
  `ApexSenseBridgeUpdater/`, `playnite/ApexSenseBridge/`, their `.csproj`/`.sln` files, C#
  namespaces and classes, `RootNamespace` and embedded resource names, the
  `ApexSenseBridge*Tests` CMake targets (most of the remaining hits in `CMakeLists.txt`) and
  `tests/ApexSenseBridgeTray.LearningTests.csproj`. The scripted Tray tests reference the
  namespaces by type name, and scripts reference the folders by path.
- **Comments** in C++ and C# that describe inherited behaviour, and the VIIPER patch in
  `third_party/` (upstream's patch, not touched).
- **Upstream history and credit:** `CHANGELOG.md` (1.1.0 and older), `RELEASE_NOTES_1.1.0.md`,
  `APEX6_DUALSENSE_VALIDATION.md` (upstream's validation reports, with links to upstream
  issues), `ROADMAP.md`, `LICENSE` (unchanged by rule), the upstream block of `.gitignore`,
  `docs/upstream/`, and the README credit and link.
- **Upstream issue tooling:** `.github/ISSUE_AUTOMATION.md`, `.github/issue-automation.json`
  and `tests/test_github_issue_automation.cjs` keep upstream repository fixtures; the
  workflows that use them are switched off.
- **Test-only names:** the named pipe in `tests/test_windows_hid_transport.cpp` and the
  `ApexSenseBridge.HidVisibilityProbe` helper type compiled by
  `scripts/Test-Apex4-Full-Session.ps1`.
- **Network text:** the `Loc_BtnSupportKofi` label ("Support on Ko-fi") stays in the language
  files, but the button is hidden and has no URL.
- **Installer docs:** the installer still ships upstream's `RELEASE_NOTES_1.1.0.md` and
  `APEX6_DUALSENSE_VALIDATION.md` into `{app}\Docs`; replace them when T5.3 builds a release.
