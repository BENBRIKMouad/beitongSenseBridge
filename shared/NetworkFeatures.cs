namespace ApexSenseBridge.Common
{
    // Every outbound network feature this fork inherited from ApexSenseBridge.
    // Upstream's endpoints belong to the upstream project, so none of them is
    // reachable from here. Each feature has one on/off switch (off) and one
    // URL constant (empty) for when this fork has its own infrastructure. A
    // feature runs only when its switch is on AND its URL is set; otherwise the
    // UI hides its entry and the code path returns before any request.
    // Compiled into the Tray and the Playnite extension.
    internal static class NetworkFeatures
    {
        // Update checker (Tray and Playnite): reads the latest GitHub release
        // and offers the update package or the setup.
        public static readonly bool UpdateCheckEnabled = false;
        // GitHub API "latest release" URL, e.g.
        // https://api.github.com/repos/<owner>/BeitongSenseBridge/releases/latest
        public const string UpdateCheckUrl = "";
        // "<owner>/<repo>" whose release downloads ReleaseSecurity accepts.
        // While empty, no downloaded setup or update package is accepted.
        public const string ReleaseRepository = "";
        // Browser page listing the releases (fallback when no asset fits).
        public const string ReleasesPageUrl = "";

        // Anonymous version statistics: the update check went through a relay
        // that counted the app version and a random installation ID.
        public static readonly bool VersionStatsEnabled = false;
        public const string VersionStatsUrl = "";

        // Report relay (Tray "Send anonymously"): posts reports to a bot that
        // files them as public issues.
        public static readonly bool ReportRelayEnabled = false;
        public const string ReportRelayUrl = "";

        // Issue tracker (Tray "Continue on GitHub"): opens a prefilled
        // "new issue" page in the browser. Base URL ending in /issues/new.
        public static readonly bool IssueTrackerEnabled = false;
        public const string IssueTrackerUrl = "";

        // Cloud game list refresh (Tray): downloads data/supported_games.json
        // from the repository. Without it the Tray uses its embedded copy.
        public static readonly bool CloudGameListEnabled = false;
        public const string CloudGameListUrl = "";

        // Donation link (Tray "Support" button). Opens a browser page only.
        public static readonly bool SupportLinkEnabled = false;
        public const string SupportLinkUrl = "";

        public static bool UpdateCheckAvailable
        {
            get { return UpdateCheckEnabled && !string.IsNullOrEmpty(UpdateCheckUrl); }
        }

        public static bool VersionStatsAvailable
        {
            get { return VersionStatsEnabled && !string.IsNullOrEmpty(VersionStatsUrl) && UpdateCheckAvailable; }
        }

        public static bool ReportRelayAvailable
        {
            get { return ReportRelayEnabled && !string.IsNullOrEmpty(ReportRelayUrl); }
        }

        public static bool IssueTrackerAvailable
        {
            get { return IssueTrackerEnabled && !string.IsNullOrEmpty(IssueTrackerUrl); }
        }

        // A written report (bug, feature, game) needs somewhere to go.
        public static bool OnlineReportsAvailable
        {
            get { return ReportRelayAvailable || IssueTrackerAvailable; }
        }

        public static bool CloudGameListAvailable
        {
            get { return CloudGameListEnabled && !string.IsNullOrEmpty(CloudGameListUrl); }
        }

        public static bool SupportLinkAvailable
        {
            get { return SupportLinkEnabled && !string.IsNullOrEmpty(SupportLinkUrl); }
        }
    }
}
