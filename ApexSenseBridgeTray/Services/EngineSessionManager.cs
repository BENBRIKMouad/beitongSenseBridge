using ApexSenseBridge.Common;
using ApexSenseBridgeTray.Common;
using ApexSenseBridgeTray.Models;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Text.RegularExpressions;
using System.Threading;

namespace ApexSenseBridgeTray.Services
{
    public class EngineSessionManager
    {
        private const string HidHideBusyMarker = "HidHide is busy: ";
        // Engine waits up to 10 s for the HidHide control device on top of its normal startup.
        private const int MinimumInitializationSeconds = 30;
        private static readonly Regex ExecutableInParentheses =
            new Regex(@"\(([^()\s]+\.exe)\)", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);

        // Recognizes the engine's "HidHide control device is held by another application" failure.
        internal static bool TryParseHidHideBusy(string reason, out string[] executables)
        {
            executables = new string[0];
            if (string.IsNullOrEmpty(reason)) return false;
            int marker = reason.IndexOf(HidHideBusyMarker, StringComparison.Ordinal);
            if (marker < 0) return false;
            var found = new List<string>();
            foreach (Match match in ExecutableInParentheses.Matches(reason.Substring(marker + HidHideBusyMarker.Length)))
                if (!found.Contains(match.Groups[1].Value)) found.Add(match.Groups[1].Value);
            executables = found.ToArray();
            return true;
        }

        // The engine prints one "WARNING: <app> is running (<exe>, <exe>). <advice>" line for each group of
        // programs that drive the same controller (src/platform/CompetingHapticsEngines.cpp).
        private static readonly Regex CompetingApps =
            new Regex(@"WARNING: .+ is running \(([^()]+)\)\.", RegexOptions.CultureInvariant);

        internal static string[] ParseCompetingApps(string line)
        {
            var match = CompetingApps.Match(line ?? string.Empty);
            return match.Success
                ? match.Groups[1].Value.Split(new[] { ", " }, StringSplitOptions.RemoveEmptyEntries)
                : new string[0];
        }

        public bool CanRetryHidHideBusy
        {
            get
            {
                string[] ignored;
                lock (syncLock)
                    return failed && !isStarting && !isStopping && activeSession == null &&
                           activeGameTitle != null && activeProfileName != null &&
                           TryParseHidHideBusy(lastReason, out ignored);
            }
        }

        public bool RetryLastStart(TraySettings settings, out string error)
        {
            string game, profile;
            int slot;
            lock (syncLock)
            {
                game = activeGameTitle; profile = activeProfileName; slot = activeApexSlot;
            }
            if (game == null || profile == null) { error = "Loc_RecoveryBusy"; return false; }
            return StartSession(game, profile, settings, slot, out error);
        }

        private const string EngineSessionMutexName =
            @"Local\BeitongSenseBridge.ActiveSession.Owner.v1";
        private readonly object syncLock = new object();
        private BridgeSession activeSession;
        private string activeGameTitle;
        private string activeProfile;
        private bool isStarting;
        private bool isStopping;
        private bool stopAfterStart;
        private string lastReason;
        private bool failed;
        private bool unexpectedExit;
        private bool controllerLost;
        private int unexpectedExitCode;
        private string controller;
        private readonly Timer healthTimer;
        private int checkingHealth;
        private string activeProfileName;
        private int activeApexSlot;
        private readonly SessionRecoveryState recovery = new SessionRecoveryState();
        private BridgeSession.SessionInfo observedExternalSession;
        private readonly Func<string> engineLocator;
        private readonly Func<string, string> controllerModelProbe;
        private readonly Func<bool> externalSessionProbe;
        private readonly string sessionDiscoveryName;
        public SessionRecoveryState Recovery { get { lock (syncLock) return recovery.Snapshot(); } }
        public bool AutomaticActivationBlocked { get { lock (syncLock) return recovery.BlocksAutomaticActivation; } }
        public void UpdateRecoveryController(bool available) { lock (syncLock) recovery.ControllerDetected(available); }
        public void DismissRecovery() { lock (syncLock) recovery.Dismiss(); StateChanged?.Invoke(); }

        public bool ResumeSession(TraySettings settings, out string error)
        {
            string game, profile;
            int slot;
            lock (syncLock)
            {
                if (activeSession != null || isStarting || isStopping || !recovery.Begin())
                { error = "Loc_RecoveryBusy"; return false; }
                game = recovery.Game; profile = recovery.Profile; slot = recovery.ApexSlot;
            }
            StateChanged?.Invoke();
            bool success = false;
            int exitCode;
            try { success = StartSessionCore(game, profile, settings, slot, true, out error, out exitCode); return success; }
            finally { lock (syncLock) { if (recovery.Resuming) recovery.Complete(success); } StateChanged?.Invoke(); }
        }

        public EngineSessionManager() : this(() => InstallLocator.ResolveEngine(),
            "Local\\BeitongSenseBridge.ActiveSession.Info.v1", IsExternalSessionActive,
            ControllerDetectionService.IdentifyModel) { }

        internal EngineSessionManager(Func<string> engineLocator, string discoveryName, Func<bool> externalSessionProbe)
            : this(engineLocator, discoveryName, externalSessionProbe, null) { }

        // controllerModelProbe takes the selected controller key and returns the Tray model kind
        // ("apex4", "betop", "unavailable", ...) of the pad a new session would open. Null skips the check.
        internal EngineSessionManager(Func<string> engineLocator, string discoveryName, Func<bool> externalSessionProbe,
                                      Func<string, string> controllerModelProbe)
        {
            this.engineLocator = engineLocator;
            this.controllerModelProbe = controllerModelProbe;
            this.externalSessionProbe = externalSessionProbe;
            sessionDiscoveryName = discoveryName;
            healthTimer = new Timer(CheckHealth, null, 500, 500);
        }

        public string StateName { get { lock (syncLock) { return isStarting ? "Starting" : isStopping ? "Stopping" : activeSession != null ? activeSession.ReadStatus().Phase.ToString() : failed ? "Failed" : "Stopped"; } } }
        public string LastReason { get { lock (syncLock) { return lastReason; } } }
        public string ActiveController { get { lock (syncLock) { return controller; } } }
        public bool ControllerLost { get { lock (syncLock) { return controllerLost; } } }
        public bool HasExternalSession { get { return externalSessionProbe(); } }
        public event Action StateChanged;

        internal static bool IsWaitingForController(string phase, bool controllerLost)
        {
            return controllerLost && phase == "Ready";
        }

        internal static string SessionStatusKey(string phase, bool controllerLost, bool interrupted)
        {
            if (interrupted) return "Loc_SessionInterrupted";
            return IsWaitingForController(phase, controllerLost) ? "Loc_SessionControllerLost" : "Loc_Session" + phase;
        }

        private bool SetControllerLost(bool lost)
        {
            if (controllerLost == lost) return false;
            controllerLost = lost;
            return true;
        }

        private static bool ReportsLostController(BridgeSession.SessionInfo info)
        {
            return info != null && info.Phase == SessionPhase.Ready && info.ControllerLost;
        }

        private void CheckHealth(object unused)
        {
            if (Interlocked.Exchange(ref checkingHealth, 1) != 0) return;
            try
            {
                string exitReason;
                bool lostToggled;
                bool stopped;
                lock (syncLock) stopped = ObserveHealth(out exitReason, out lostToggled);
                if (lostToggled) StateChanged?.Invoke();
                if (!stopped) return;
                StateChanged?.Invoke();
                SessionStopped?.Invoke(exitReason);
            }
            catch (Exception ex) { RaiseLogMessage("Session health: " + ex.Message); }
            finally { Interlocked.Exchange(ref checkingHealth, 0); }
        }

        private bool ObserveHealth(out string exitReason, out bool lostToggled)
        {
            exitReason = null;
            lostToggled = false;
            if (activeSession == null)
            {
                if (isStarting || isStopping) return false;
                var external = BridgeSession.ReadActiveSession(sessionDiscoveryName);
                if (external != null && external.Owner != "Tray")
                {
                    observedExternalSession = external;
                    lostToggled = SetControllerLost(ReportsLostController(external));
                    if (external.Phase == SessionPhase.Ready) recovery.Clear();
                    return false;
                }
                lostToggled = SetControllerLost(false);
                if (observedExternalSession == null) return false;
                var previous = observedExternalSession;
                observedExternalSession = null;
                var final = BridgeSession.ReadSessionStatus(previous.Token);
                if (final == null || final.Phase != SessionPhase.Failed ||
                    !recovery.Offer(previous.Game, previous.Profile, 0, final.Interruption, final.Stages, previous.Owner)) return false;
                activeGameTitle = previous.Game;
                activeProfile = previous.Profile;
                controller = previous.Controller;
                failed = true;
                lastReason = final.Message;
                exitReason = lastReason;
                return true;
            }
            var status = activeSession.ReadStatus();
            if (activeSession.ProcessId != 0)
            {
                lostToggled = SetControllerLost(ReportsLostController(status));
                return false;
            }
            SetControllerLost(false);
            failed = status.Phase != SessionPhase.Stopped;
            lastReason = status.Message;
            if (string.IsNullOrWhiteSpace(lastReason) || status.Phase == SessionPhase.Ready || status.Phase == SessionPhase.Stopping)
                lastReason = "Le moteur s'est arrêté de façon inattendue.";
            exitReason = lastReason;
            unexpectedExit = true;
            unexpectedExitCode = status.ExitCode;
            if (!recovery.Offer(activeGameTitle, activeProfileName, activeApexSlot, status.Interruption, status.Stages)) recovery.Clear();
            activeSession.Dispose();
            activeSession = null;
            return true;
        }

        public void Dispose() { healthTimer.Dispose(); }

        public bool TryTakeUnexpectedExit(out int exitCode, out string reason)
        {
            lock (syncLock)
            {
                exitCode = unexpectedExitCode;
                reason = lastReason;
                if (!unexpectedExit || activeSession != null || isStarting || isStopping) return false;
                unexpectedExit = false;
                return true;
            }
        }

        public void ReportActivationRefused(string gameTitle, string reason)
        {
            lock (syncLock)
            {
                if (activeSession != null || isStarting || isStopping || recovery.BlocksAutomaticActivation) return;
                activeGameTitle = gameTitle;
                activeProfile = null;
                lastReason = reason;
                failed = true;
            }
            StateChanged?.Invoke();
        }

        public bool IsSessionActive
        {
            get
            {
                lock (syncLock)
                {
                    return activeSession != null;
                }
            }
        }

        public bool IsBusy
        {
            get
            {
                lock (syncLock)
                {
                    return isStarting || isStopping;
                }
            }
        }

        public bool IsSessionHealthy
        {
            get
            {
                lock (syncLock)
                {
                    return activeSession != null && activeSession.ProcessId != 0;
                }
            }
        }

        public string ActiveGameTitle
        {
            get
            {
                lock (syncLock)
                {
                    return activeGameTitle ?? "Aucun";
                }
            }
        }

        public string ActiveProfile
        {
            get
            {
                lock (syncLock)
                {
                    return activeProfile ?? "none";
                }
            }
        }

        public event Action<string, string> SessionStarted;
        public event Action<string> SessionStopped;
        public event Action<string> SessionError;
        public event Action<string> LogMessage;
        public event Action SteamAlreadyRunning;
        // Raised once per started session with the executables that compete for the controller.
        public event Action<string[]> CompetingAppsRunning;

        public bool StartSession(string gameTitle, string profileName, TraySettings settings, out string error)
        {
            return StartSession(gameTitle, profileName, settings, 0, out error);
        }

        public bool StartSession(string gameTitle, string profileName, TraySettings settings,
                                 int apexProfileSlot, out string error)
        {
            int exitCode;
            return StartSession(gameTitle, profileName, settings, apexProfileSlot, out error, out exitCode);
        }

        public bool StartSession(string gameTitle, string profileName, TraySettings settings,
                                 int apexProfileSlot, out string error, out int exitCode)
        {
            return StartSessionCore(gameTitle, profileName, settings, apexProfileSlot, false, out error, out exitCode);
        }

        private bool StartSessionCore(string gameTitle, string profileName, TraySettings settings,
                                 int apexProfileSlot, bool resuming, out string error, out int exitCode)
        {
            error = null;
            exitCode = 0;
            int engineExitCode = 0;

            lock (syncLock)
            {
                if (activeSession != null || isStarting || isStopping)
                {
                    error = "Une session est déjà active ou en cours d'initialisation.";
                    return false;
                }
                if (!resuming && recovery.BlocksAutomaticActivation)
                { error = "Loc_RecoveryBusy"; return false; }
                if (!resuming) recovery.Clear();
                isStarting = true;
                stopAfterStart = false;
                activeGameTitle = gameTitle;
                activeProfile = profileName + (apexProfileSlot > 0 ? " / APEX " + apexProfileSlot : "");
                lastReason = null;
                failed = false;
                unexpectedExit = false;
                controllerLost = false;
                controller = null;
                activeProfileName = profileName;
                activeApexSlot = apexProfileSlot;
            }
            StateChanged?.Invoke();

            try
            {
                if (externalSessionProbe())
                {
                    error = "Une session BeitongSenseBridge gérée par Playnite ou une autre application est déjà active.";
                    RaiseLogMessage(error + " Le Tray laisse cette session intacte.");
                    RaiseSessionError(error);
                    return false;
                }

                var enginePath = engineLocator();
                if (string.IsNullOrWhiteSpace(enginePath))
                {
                    error = "BeitongSenseBridge.exe est introuvable. Veuillez installer ou réparer BeitongSenseBridge.";
                    RaiseSessionError(error);
                    return false;
                }

                // Betop sessions take different arguments (see BuildArguments), so ask which pad opens.
                string controllerModel = controllerModelProbe != null
                    ? controllerModelProbe(settings != null ? settings.SelectedControllerKey : null) : null;
                if (controllerModel == BetopControllers.Model && apexProfileSlot > 0)
                {
                    apexProfileSlot = 0; // A Betop pad has no onboard profile slots.
                    lock (syncLock) { activeProfile = profileName; activeApexSlot = 0; }
                }

                var args = BuildSessionArguments(profileName, settings, apexProfileSlot, gameTitle, controllerModel) +
                    ControllerSelection.DeviceIndexArgument(settings != null ? settings.SelectedControllerKey : null);
                RaiseLogMessage(string.Format("Starting bridge: {0} {1}", enginePath, args));

                int timeoutSec = Math.Max(MinimumInitializationSeconds,
                    settings != null ? settings.InitializationTimeoutSeconds : 20);
                var competingApps = new List<string>();
                var session = BridgeSession.TryStart(
                    enginePath,
                    args,
                    TimeSpan.FromSeconds(timeoutSec),
                    msg => RaiseLogMessage(msg),
                    err =>
                    {
                        lock (competingApps) competingApps.AddRange(ParseCompetingApps(err));
                        bool warning = err != null && err.StartsWith("[bridge] WARNING", StringComparison.OrdinalIgnoreCase);
                        RaiseLogMessage((warning ? "[WARN] " : "[ERROR] ") + err);
                    },
                    out error, gameTitle, activeProfile, sessionDiscoveryName, progressChanged: state =>
                    {
                        if (state.Phase == SessionPhase.Failed) engineExitCode = state.ExitCode;
                        lock (syncLock) recovery.Observe(state.Stages);
                    });

                if (session == null)
                {
                    exitCode = engineExitCode;
                    RaiseSessionError(error ?? "Échec du démarrage du bridge.");
                    return false;
                }

                bool cancelled;
                lock (syncLock)
                {
                    cancelled = stopAfterStart;
                    if (!cancelled)
                    {
                        activeSession = session;
                        activeGameTitle = gameTitle;
                        activeProfile = profileName + (apexProfileSlot > 0 ? " / APEX " + apexProfileSlot : "");
                        var status = session.ReadStatus();
                        controller = status.Message != null && status.Message.StartsWith("ASB_READY|") ? status.Message.Substring(10) : null;
                    }
                }
                if (cancelled)
                {
                    session.StopAndEnsureExit(TimeSpan.FromSeconds(15), TimeSpan.FromSeconds(5));
                    session.Dispose();
                    error = "Initialisation annulée.";
                    return false;
                }

                try
                {
                    if (session.ProcessId != 0)
                    {
                        var engineStartTicks = ProcessLiveness.TryGetCreationTimeUtcTicks((uint)session.ProcessId);
                        if (engineStartTicks > 0 &&
                            SteamProcessChecker.ShouldWarn(new DateTime(engineStartTicks, DateTimeKind.Utc)))
                        {
                            var handler = SteamAlreadyRunning;
                            if (handler != null) handler();
                        }
                    }
                }
                catch { }

                string[] competing;
                lock (competingApps) competing = competingApps.ToArray();
                if (competing.Length > 0) CompetingAppsRunning?.Invoke(competing);

                var startHandler = SessionStarted;
                if (startHandler != null)
                {
                    startHandler(gameTitle, profileName);
                }
                return true;
            }
            finally
            {
                lock (syncLock)
                {
                    isStarting = false;
                }
                StateChanged?.Invoke();
            }
        }

        public void StopSession(string reason)
        {
            BridgeSession sessionToStop = null;
            lock (syncLock)
            {
                recovery.Clear();
                unexpectedExit = false;
                if (isStarting && activeSession == null) stopAfterStart = true;
                if (activeSession == null) return;
                sessionToStop = activeSession;
                activeSession = null;
                isStopping = true;
                activeGameTitle = null;
                activeProfile = null;
                failed = false;
                controllerLost = false;
                lastReason = reason;
            }

            RaiseLogMessage(string.Format("Stopping session: {0}", reason));

            StateChanged?.Invoke();
            if (sessionToStop != null)
            {
                var clean = sessionToStop.StopAndEnsureExit(
                    TimeSpan.FromSeconds(15), TimeSpan.FromSeconds(5));
                var final = sessionToStop.ReadStatus();
                lock (syncLock)
                {
                    isStopping = false;
                    if (!clean || final.Phase == SessionPhase.Failed)
                    {
                        failed = true;
                        lastReason = !clean ? "L'arrêt du moteur n'a pas été confirmé." : final.Message;
                    }
                }
                sessionToStop.Dispose();
            }
            StateChanged?.Invoke();

            var stopHandler = SessionStopped;
            if (stopHandler != null)
            {
                stopHandler(reason);
            }
        }

        private void RaiseSessionError(string err)
        {
            lock (syncLock) { lastReason = err; failed = true; }
            StateChanged?.Invoke();
            var errHandler = SessionError;
            if (errHandler != null)
            {
                errHandler(err);
            }
        }

        internal static bool IsExternalSessionActive()
        {
            try
            {
                using (var sessionMutex = Mutex.OpenExisting(EngineSessionMutexName))
                {
                    try
                    {
                        if (!sessionMutex.WaitOne(0)) return true;
                        sessionMutex.ReleaseMutex();
                        return false;
                    }
                    catch (AbandonedMutexException)
                    {
                        // The previous engine crashed. This thread now owns the
                        // abandoned mutex; release it and let the engine's
                        // recovery marker perform its normal cleanup.
                        sessionMutex.ReleaseMutex();
                        return false;
                    }
                }
            }
            catch (WaitHandleCannotBeOpenedException)
            {
                return false;
            }
            catch (UnauthorizedAccessException)
            {
                // Fail closed: launching a second engine is unsafe if ownership
                // cannot be inspected.
                return true;
            }
        }

        private void RaiseLogMessage(string msg)
        {
            var logHandler = LogMessage;
            if (logHandler != null)
            {
                logHandler(msg);
            }
        }

        // Engine arguments for the pad that will open: Betop pads get their own, shorter list.
        internal static string BuildSessionArguments(string profileName, TraySettings settings,
                                                     int apexProfileSlot, string gameTitle, string controllerModel)
        {
            return controllerModel == BetopControllers.Model
                ? BuildBetopArguments(profileName, settings, gameTitle)
                : BuildArguments(profileName, settings, apexProfileSlot, gameTitle);
        }

        private static string BuildArguments(string profileName, TraySettings settings,
                                             int apexProfileSlot, string gameTitle)
        {
            var arguments = BridgeArguments.Build(
                profileName, false, 12, false, apexProfileSlot,
                zoneEmulation: settings == null || settings.ZoneEmulation,
                apex6Rate2k: settings == null || settings.Apex6Rate2kHz);
            // Send all model profiles; only the engine's verified device selects
            // one. A stale UI label / hot swap can never select another model's data.
            return arguments + (settings != null
                ? settings.BuildControllerCalibrationArguments(settings.GetGameTuning(gameTitle))
                : string.Empty);
        }

        // The Betop per-model settings (or the game's own tuning) become plain engine options.
        // No --controller-calibration: the engine has no Betop entry for it and would refuse to start.
        private static string BuildBetopArguments(string profileName, TraySettings settings, string gameTitle)
        {
            var calibration = settings != null ? settings.GetControllerCalibration(BetopControllers.Model) : null;
            if (calibration == null) calibration = new ControllerCalibration();
            int trigger = calibration.TriggerStrengthPercent;
            int vibration = calibration.VibrationStrengthPercent;
            int threshold = calibration.HapticThresholdPercent;
            var tuning = settings != null ? settings.GetGameTuning(gameTitle) : null;
            if (tuning != null)
            {
                trigger = tuning.TriggerStrengthPercent;
                vibration = tuning.VibrationStrengthPercent;
                threshold = tuning.HapticThresholdPercent;
            }
            return BridgeArguments.BuildBetop(profileName, calibration.EnableRumble, threshold, trigger, vibration);
        }
    }
}
