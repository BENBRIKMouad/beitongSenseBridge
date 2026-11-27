using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text.RegularExpressions;

namespace ApexSenseBridgeTray.Services
{
    // Everything the Tray knows about Betop KP70-family pads. The engine owns the
    // protocol (src/betop/BetopProtocol.h); the Tray only needs to recognise a pad
    // from the engine's own output and to name it for people.
    internal static class BetopControllers
    {
        // The Tray-side model kind, next to "apex4" / "apex5" / "apex6".
        internal const string Model = "betop";

        internal const int VendorId = 0x20BC;

        // Slider limits for the Betop per-model settings.
        // The engine's bridge-triggers parser still rejects --trigger-strength above
        // 100 (src/cli/BridgeOptions.cpp), although the Betop translator accepts 0..200.
        // Raise this to 200 once the engine allows it.
        internal const int TriggerStrengthMaximum = 100;
        internal const int VibrationStrengthMaximum = 200;
        internal const int HapticThresholdMaximum = 95;

        // The Diagnostics window runs engine commands. test-trigger, test-rumble and clear
        // accept a Betop pad (same flags as APEX); test-rgb and test-gyro refuse it (exit 15),
        // because the pad has no host-controlled lightbar and no motion data over PC.
        internal const bool RgbTestSupported = false;
        internal const bool GyroTestSupported = false;

        internal sealed class Identity
        {
            // Engine short id: KP70, KP70B, KP70A1, KP70C, KP70C1..KP70C4.
            public string ModelId;
            public bool Dongle;
        }

        // Wired pad PIDs; the 2.4 GHz dongle of each model is the next PID
        // (BetopProtocol.h: 0x512F/0x5130, 0x515F/0x5160, ...).
        private static readonly KeyValuePair<int, string>[] WiredPids =
        {
            new KeyValuePair<int, string>(0x512F, "KP70"),
            new KeyValuePair<int, string>(0x515F, "KP70B"),
            new KeyValuePair<int, string>(0x516D, "KP70A1"),
            new KeyValuePair<int, string>(0x5173, "KP70C"),
            new KeyValuePair<int, string>(0x518A, "KP70C1"),
            new KeyValuePair<int, string>(0x518C, "KP70C2"),
            new KeyValuePair<int, string>(0x519B, "KP70C3"),
            new KeyValuePair<int, string>(0x519D, "KP70C4")
        };

        internal static IEnumerable<KeyValuePair<int, string>> WiredProductIds { get { return WiredPids; } }

        // Parses the first line of `identify` ("Verified: Betop KP70C (dongle)") and the
        // controller name of the session-ready line (the same text without "Verified: ").
        internal static Identity TryParseIdentity(string output)
        {
            var match = Regex.Match(output ?? string.Empty,
                @"Verified:\s+Betop\s+(KP70[A-Z0-9]*)\s+\((wired|dongle)\)", RegexOptions.IgnoreCase);
            if (!match.Success) return null;
            return new Identity
            {
                ModelId = match.Groups[1].Value.ToUpperInvariant(),
                Dongle = string.Equals(match.Groups[2].Value, "dongle", StringComparison.OrdinalIgnoreCase)
            };
        }

        // Reads the VID:PID line of a `list` candidate fingerprint
        // ("VID:PID 0x20BC:0x5174"); null when it is not a known Betop pad.
        internal static Identity FromFingerprint(string fingerprint)
        {
            var match = Regex.Match(fingerprint ?? string.Empty,
                @"VID:PID\s+(?:0x)?([0-9A-Fa-f]{4}):(?:0x)?([0-9A-Fa-f]{4})", RegexOptions.IgnoreCase);
            if (!match.Success) return null;
            int vendor = int.Parse(match.Groups[1].Value, NumberStyles.HexNumber, CultureInfo.InvariantCulture);
            int product = int.Parse(match.Groups[2].Value, NumberStyles.HexNumber, CultureInfo.InvariantCulture);
            if (vendor != VendorId) return null;
            foreach (var wired in WiredPids)
            {
                if (product == wired.Key) return new Identity { ModelId = wired.Value, Dongle = false };
                if (product == wired.Key + 1) return new Identity { ModelId = wired.Value, Dongle = true };
            }
            return null;
        }

        internal static string DisplayName(string modelId)
        {
            if (string.IsNullOrEmpty(modelId)) return "KP70";
            // KP70C and its four editions are the 6D upgrade of the KP70.
            if (modelId.Length > 5 && modelId.StartsWith("KP70C", StringComparison.Ordinal))
                return "KP70 6D " + modelId.Substring(4);
            return modelId == "KP70C" ? "KP70 6D" : modelId;
        }

        internal static string Label(Identity identity)
        {
            return identity == null ? null
                : "Betop " + DisplayName(identity.ModelId) + " (" + (identity.Dongle ? "dongle" : "wired") + ")";
        }

        internal static string LabelFromFingerprint(string fingerprint)
        {
            return Label(FromFingerprint(fingerprint));
        }

        internal static string LabelFromIdentityOutput(string output)
        {
            return Label(TryParseIdentity(output));
        }
    }
}
