using ApexSenseBridgeTray.Services;
using System;

namespace ApexSenseBridgeTray.Common
{
    // Turns a session failure reason into text for the user. A reason is either the engine's own
    // message or a "Loc_" key set by the Tray.
    internal static class SessionReasonText
    {
        public static string Describe(string reason)
        {
            if (string.IsNullOrWhiteSpace(reason)) return reason;
            return reason.StartsWith("Loc_", StringComparison.Ordinal)
                ? LocalizationManager.Get(reason)
                : TryLocalizeHidHideBusy(reason) ?? reason;
        }

        // Localized text for the engine's "HidHide control device is busy" failure; null for any other reason.
        public static string TryLocalizeHidHideBusy(string reason)
        {
            string[] executables;
            if (!EngineSessionManager.TryParseHidHideBusy(reason, out executables)) return null;
            return executables.Length == 0
                ? LocalizationManager.Get("Loc_HidHideBusyUnknown")
                : LocalizationManager.Format("Loc_HidHideBusy", string.Join(", ", executables));
        }
    }
}
