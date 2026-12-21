using Playnite.SDK;
using Playnite.SDK.Events;
using Playnite.SDK.Models;
using Playnite.SDK.Plugins;
using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Controls;
using ApexSenseBridge.Common;

namespace ApexSenseBridge
{
    public class ApexSenseBridge : GenericPlugin
    {
        private static readonly ILogger logger = LogManager.GetLogger();
        private const string UpdateNotificationId = "BeitongSenseBridge_UpdateAvailable";
        private readonly object sessionLock = new object();
        private readonly ApexSenseBridgeSettingsViewModel settings;
        private BridgeSession activeSession;
        private Guid activeGameId;

        public override Guid Id { get; } = Guid.Parse("8e5cecb9-2b9f-46cb-83eb-694f254d4207");

        public ApexSenseBridge(IPlayniteAPI api) : base(api)
        {
            settings = new ApexSenseBridgeSettingsViewModel(this);
            Properties = new GenericPluginProperties
            {
                HasSettings = true
            };
        }

        public override void OnApplicationStarted(OnApplicationStartedEventArgs args)
        {
            base.OnApplicationStarted(args);

            Task.Run(() => UpdateManager.CleanupUpdateLeftovers());

            if (settings.Settings.AutoCheckUpdates && UpdateManager.IsAvailable)
            {
                Task.Run(async () =>
                {
                    try
                    {
                        await Task.Delay(3000);

                        var result = await UpdateManager.CheckForUpdateAsync(null, settings.StatsInstallId());
                        settings.Settings.LastUpdateCheckUtc = DateTime.UtcNow;

                        if (result.IsUpdateAvailable && !string.IsNullOrWhiteSpace(result.SetupDownloadUrl))
                        {
                            logger.Info($"BeitongSenseBridge update available: {result.TagName}");

                            PlayniteApi.Notifications.Add(new NotificationMessage(
                                UpdateNotificationId,
                                $"Beitong Sense Bridge {result.TagName} is available. Click here to install it in the background.",
                                NotificationType.Info,
                                () =>
                                {
                                    InstallUpdateWithProgress(result);
                                }));
                        }
                    }
                    catch (Exception ex)
                    {
                        logger.Warn(ex, "Background update check failed.");
                    }
                });
            }
        }

        private void InstallUpdateWithProgress(UpdateCheckResult result)
        {
            PlayniteApi.Dialogs.ActivateGlobalProgress(
                progressArgs =>
                {
                    progressArgs.CurrentProgressValue = 0;
                    progressArgs.Text = "Downloading the Beitong Sense Bridge update...";

                    var progress = new Progress<double>(p =>
                    {
                        progressArgs.CurrentProgressValue = p;
                        progressArgs.Text = $"Downloading: {p:0}%";
                    });
                    var status = new Progress<string>(text =>
                    {
                        progressArgs.Text = text;
                    });

                    try
                    {
                        var outcome = UpdateManager.InstallUpdateAsync(
                            result.TagName,
                            result.SetupDownloadUrl,
                            result.UpdatePackageUrl,
                            ResolveBridgeExecutable(settings.Settings),
                            HasActiveBridgeSession,
                            progress,
                            status).GetAwaiter().GetResult();

                        switch (outcome.Outcome)
                        {
                            case UpdateInstallOutcome.Installed:
                                PlayniteApi.Notifications.Remove(UpdateNotificationId);
                                PlayniteApi.Dialogs.ShowMessage(
                                    $"Update {result.TagName} was installed.\n\nRestart Playnite to load the new version of the extension.",
                                    "Beitong Sense Bridge - Update");
                                break;
                            case UpdateInstallOutcome.InstalledRestartRequired:
                                PlayniteApi.Notifications.Remove(UpdateNotificationId);
                                PlayniteApi.Dialogs.ShowMessage(outcome.Message, "Beitong Sense Bridge - Update");
                                break;
                            default:
                                if (!string.IsNullOrWhiteSpace(outcome.Message))
                                {
                                    PlayniteApi.Dialogs.ShowErrorMessage(outcome.Message, "Beitong Sense Bridge");
                                }
                                break;
                        }
                    }
                    catch (Exception ex)
                    {
                        logger.Error(ex, "Failed to download and install update via notification.");
                        PlayniteApi.Dialogs.ShowErrorMessage($"The update failed: {ex.Message}", "Beitong Sense Bridge");
                    }
                },
                new GlobalProgressOptions("Beitong Sense Bridge update", false) { IsIndeterminate = false });
        }

        public override void OnGameStarting(OnGameStartingEventArgs args)
        {
            bool automatic;
            string detectionReason;
            var profile = settings.Settings.ResolveProfile(
                args.Game, out automatic, out detectionReason);
            if (profile == null)
            {
                return;
            }

            if (automatic)
            {
                logger.Info($"BeitongSenseBridge automatically selected {profile.ProfileType} for " +
                            $"{args.Game.Name} from {detectionReason}.");
            }

            lock (sessionLock)
            {
                if (activeSession != null)
                {
                    CancelStartup(args, "Another Beitong Sense Bridge session is already active.");
                    return;
                }

                var bridgeExecutable = ResolveBridgeExecutable(settings.Settings);
                if (string.IsNullOrWhiteSpace(bridgeExecutable))
                {
                    CancelStartup(args,
                        "BeitongSenseBridge.exe was not found. Select it in the Playnite extension settings.");
                    return;
                }

                var arguments = BuildBridgeArguments(profile);
                string error;
                var session = BridgeSession.TryStart(
                    bridgeExecutable,
                    arguments,
                    TimeSpan.FromSeconds(settings.Settings.InitializationTimeoutSeconds),
                    msg => logger.Info(msg),
                    msg => logger.Error(msg),
                    out error, args.Game.Name, profile.ProfileType + " / APEX " + profile.ApexProfileSlot);
                if (session == null)
                {
                    CancelStartup(args, error);
                    return;
                }

                activeSession = session;
                activeGameId = args.Game.Id;
                logger.Info($"BeitongSenseBridge ready for {args.Game.Name} ({args.Game.Id}).");
            }
        }

        public override void OnGameStopped(OnGameStoppedEventArgs args)
        {
            StopSession(args.Game.Id, "game stopped");
        }

        public override void OnGameStartupCancelled(OnGameStartupCancelledEventArgs args)
        {
            StopSession(args.Game.Id, "game startup cancelled");
        }

        public override void OnApplicationStopped(OnApplicationStoppedEventArgs args)
        {
            StopSession(null, "Playnite stopped");
        }

        public override IEnumerable<GameMenuItem> GetGameMenuItems(GetGameMenuItemsArgs args)
        {
            var games = args.Games?.ToList() ?? new List<Game>();
            var configured = games.Count == 1
                ? settings.Settings.FindProfile(games[0].Id)
                : null;
            var activation = configured?.ActivationMode ?? BridgeActivationMode.Automatic;
            var remapping = configured?.RemappingMode ?? TouchpadRemappingMode.Automatic;
            var apexProfile = configured?.ApexProfileSlot ?? 0;

            var automaticActivationLabel = "Automatic";
            var automaticRemappingLabel = "Automatic";
            BridgeProfileType detectedProfile;
            string ignoredReason;
            if (games.Count == 1 && AutomaticProfileDetector.TryDetect(
                    games[0], out detectedProfile, out ignoredReason))
            {
                automaticActivationLabel = "Automatic (recognized game)";
                automaticRemappingLabel = "Automatic (" +
                    GameBridgeProfile.GetProfileDisplayName(detectedProfile) + ")";
            }

            yield return CreateMenuItem(
                "Beitong Sense Bridge|Activation",
                Mark(activation == BridgeActivationMode.Automatic) + automaticActivationLabel,
                action => SetActivations(action.Games, BridgeActivationMode.Automatic));
            yield return CreateMenuItem(
                "Beitong Sense Bridge|Activation",
                Mark(activation == BridgeActivationMode.Enabled) + "Enabled",
                action => SetActivations(action.Games, BridgeActivationMode.Enabled));
            yield return CreateMenuItem(
                "Beitong Sense Bridge|Activation",
                Mark(activation == BridgeActivationMode.Disabled) + "Disabled",
                action => SetActivations(action.Games, BridgeActivationMode.Disabled));

            yield return CreateMenuItem(
                "Beitong Sense Bridge|Touchpad remapping",
                Mark(remapping == TouchpadRemappingMode.Automatic) + automaticRemappingLabel,
                action => SetRemappings(action.Games, TouchpadRemappingMode.Automatic));
            yield return CreateMenuItem(
                "Beitong Sense Bridge|Touchpad remapping",
                Mark(remapping == TouchpadRemappingMode.None) + "None",
                action => SetRemappings(action.Games, TouchpadRemappingMode.None));
            foreach (var choice in new[]
            {
                TouchpadRemappingMode.SpiderMan2,
                TouchpadRemappingMode.MilesMorales,
                TouchpadRemappingMode.GhostOfTsushima,
                TouchpadRemappingMode.Warframe,
                TouchpadRemappingMode.DeathStranding2,
                TouchpadRemappingMode.AlanWake2
            })
            {
                var selectedChoice = choice;
                yield return CreateMenuItem(
                    "Beitong Sense Bridge|Touchpad remapping",
                    Mark(remapping == selectedChoice) +
                        GameBridgeProfile.GetRemappingDisplayName(selectedChoice),
                    action => SetRemappings(action.Games, selectedChoice));
            }

            yield return CreateMenuItem(
                "Beitong Sense Bridge|APEX profile",
                Mark(apexProfile == 0) + "Keep the current profile",
                action => SetApexProfiles(action.Games, 0));
            for (var slot = 1; slot <= 4; slot++)
            {
                var selectedSlot = slot;
                yield return CreateMenuItem(
                    "Beitong Sense Bridge|APEX profile",
                    Mark(apexProfile == selectedSlot) + "Profile " + selectedSlot,
                    action => SetApexProfiles(action.Games, selectedSlot));
            }
        }

        private IEnumerable<GameMenuItem> GetLegacyGameMenuItems(GetGameMenuItemsArgs args)
        {
            var games = args.Games?.ToList() ?? new List<Game>();
            if (games.Count == 1)
            {
                var game = games[0];
                var profile = settings.Settings.FindProfile(game.Id);
                var isStandard = profile != null && profile.ProfileType == BridgeProfileType.StandardDualSense;
                var isSpiderMan2 = profile != null && profile.ProfileType == BridgeProfileType.SpiderMan2;
                var isDisabled = profile != null && profile.ProfileType == BridgeProfileType.Disabled;
                var isAutomatic = profile == null;

                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = (isStandard ? "✓ " : "   ") + "Standard DualSense",
                    Action = action => SetProfiles(action.Games, BridgeProfileType.StandardDualSense)
                };
                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = (isSpiderMan2 ? "✓ " : "   ") + "Spider-Man 2",
                    Action = action => SetProfiles(action.Games, BridgeProfileType.SpiderMan2)
                };
                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = (isDisabled ? "✓ " : "   ") + "Disable for this game",
                    Action = action => DisableProfiles(action.Games)
                };
                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = (isAutomatic ? "✓ " : "   ") + "Use automatic detection",
                    Action = action => RestoreAutomaticProfiles(action.Games)
                };
            }
            else
            {
                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = "Enable the standard DualSense profile",
                    Action = action => SetProfiles(action.Games, BridgeProfileType.StandardDualSense)
                };
                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = "Enable the Spider-Man 2 profile",
                    Action = action => SetProfiles(action.Games, BridgeProfileType.SpiderMan2)
                };
                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = "Disable for the selection",
                    Action = action => DisableProfiles(action.Games)
                };
                yield return new GameMenuItem
                {
                    MenuSection = "Beitong Sense Bridge",
                    Description = "Use automatic detection",
                    Action = action => RestoreAutomaticProfiles(action.Games)
                };
            }
        }

        public override ISettings GetSettings(bool firstRunSettings)
        {
            return settings;
        }

        public override UserControl GetSettingsView(bool firstRunSettings)
        {
            return new ApexSenseBridgeSettingsView();
        }

        internal string ResolveBridgeExecutable(ApexSenseBridgeSettings value)
        {
            return InstallLocator.ResolveEngine(value?.BridgeExecutablePath);
        }

        internal bool HasActiveBridgeSession()
        {
            if (!Monitor.TryEnter(sessionLock))
            {
                return true;
            }
            try
            {
                if (activeSession != null)
                {
                    return true;
                }
            }
            finally
            {
                Monitor.Exit(sessionLock);
            }
            return BridgeSession.ReadActiveSession() != null;
        }

        internal void SaveSettings(ApexSenseBridgeSettings value)
        {
            SavePluginSettings(value);
        }

        private string BuildBridgeArguments(GameBridgeProfile profile)
        {
            string gestureProfile;
            switch (profile.ProfileType)
            {
                case BridgeProfileType.SpiderMan2:
                    gestureProfile = "spider-man-2";
                    break;
                case BridgeProfileType.MilesMorales:
                    gestureProfile = "miles-morales";
                    break;
                case BridgeProfileType.GhostOfTsushima:
                    gestureProfile = "ghost-of-tsushima";
                    break;
                case BridgeProfileType.Warframe:
                    gestureProfile = "warframe";
                    break;
                case BridgeProfileType.DeathStranding2:
                    gestureProfile = "death-stranding-2";
                    break;
                case BridgeProfileType.AlanWake2:
                    gestureProfile = "alan-wake-2";
                    break;
                default:
                    gestureProfile = "none";
                    break;
            }
            return BridgeArguments.Build(
                gestureProfile,
                settings.Settings.EnableRumble,
                settings.Settings.HapticThresholdPercent,
                settings.Settings.SyncLightbar,
                profile.ApexProfileSlot,
                100,
                settings.Settings.VibrationStrengthPercent,
                settings.Settings.Apex4GyroStrengthPercent,
                settings.Settings.Apex4GyroYawStrengthPercent,
                settings.Settings.ZoneEmulation,
                settings.Settings.LightbarBrightnessPercent);
        }

        private static string Mark(bool selected)
        {
            return selected ? "✓ " : "   ";
        }

        private static GameMenuItem CreateMenuItem(
            string section,
            string description,
            Action<GameMenuItemActionArgs> action)
        {
            return new GameMenuItem
            {
                MenuSection = section,
                Description = description,
                Action = action
            };
        }

        private void SetActivations(
            IEnumerable<Game> games, BridgeActivationMode activationMode)
        {
            var list = games?.ToList() ?? new List<Game>();
            foreach (var game in list)
            {
                settings.Settings.SetActivation(game, activationMode);
            }
            settings.SaveNow();
            logger.Info($"BeitongSenseBridge activation set to {activationMode} for {list.Count} game(s).");
        }

        private void SetRemappings(
            IEnumerable<Game> games, TouchpadRemappingMode remappingMode)
        {
            var list = games?.ToList() ?? new List<Game>();
            foreach (var game in list)
            {
                settings.Settings.SetRemapping(game, remappingMode);
            }
            settings.SaveNow();
            logger.Info($"BeitongSenseBridge remapping set to {remappingMode} for {list.Count} game(s).");
        }

        private void SetApexProfiles(IEnumerable<Game> games, int slot)
        {
            var list = games?.ToList() ?? new List<Game>();
            foreach (var game in list)
            {
                settings.Settings.SetApexProfile(game, slot);
            }
            settings.SaveNow();
            logger.Info($"BeitongSenseBridge onboard profile set to {slot} for {list.Count} game(s).");
        }

        private void SetProfiles(IEnumerable<Game> games, BridgeProfileType profileType)
        {
            var list = games?.ToList() ?? new List<Game>();
            foreach (var game in list)
            {
                settings.Settings.SetProfile(game, profileType);
            }
            settings.SaveNow();
            if (list.Count > 0)
            {
                var displayName = GameBridgeProfile.GetProfileDisplayName(profileType);
                PlayniteApi.Dialogs.ShowMessage(
                    $"Profile \"{displayName}\" enabled for {list.Count} game(s).",
                    "Beitong Sense Bridge");
            }
        }

        private void DisableProfiles(IEnumerable<Game> games)
        {
            var list = games?.ToList() ?? new List<Game>();
            foreach (var game in list)
            {
                settings.Settings.SetProfile(game, BridgeProfileType.Disabled);
            }
            settings.SaveNow();
            if (list.Count > 0)
            {
                PlayniteApi.Dialogs.ShowMessage(
                    $"Beitong Sense Bridge disabled for {list.Count} game(s).",
                    "Beitong Sense Bridge");
            }
        }

        private void RestoreAutomaticProfiles(IEnumerable<Game> games)
        {
            var list = games?.ToList() ?? new List<Game>();
            foreach (var game in list)
            {
                settings.Settings.RemoveProfile(game.Id);
            }
            settings.SaveNow();
            if (list.Count > 0)
            {
                PlayniteApi.Dialogs.ShowMessage(
                    $"Automatic detection restored for {list.Count} game(s).",
                    "Beitong Sense Bridge");
            }
        }

        private void StopSession(Guid? gameId, string reason)
        {
            BridgeSession session = null;
            lock (sessionLock)
            {
                if (activeSession == null || (gameId.HasValue && activeGameId != gameId.Value))
                {
                    return;
                }
                session = activeSession;
                activeSession = null;
                activeGameId = Guid.Empty;
            }

            logger.Info($"Stopping BeitongSenseBridge session: {reason}.");
            if (!session.StopAndEnsureExit(TimeSpan.FromSeconds(15), TimeSpan.FromSeconds(5)))
            {
                logger.Error("BeitongSenseBridge did not stop within 15 seconds after the stop signal.");
            }
            session.Dispose();
        }

        private void CancelStartup(OnGameStartingEventArgs args, string message)
        {
            args.CancelStartup = true;
            logger.Error($"Game startup cancelled by BeitongSenseBridge: {message}");
            PlayniteApi.Dialogs.ShowErrorMessage(message, "Beitong Sense Bridge");
        }

    }
}
