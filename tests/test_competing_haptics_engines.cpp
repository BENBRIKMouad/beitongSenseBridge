#ifdef NDEBUG
#undef NDEBUG
#endif

#include "platform/CompetingHapticsEngines.h"

#include <cassert>
#include <string>
#include <vector>

int main() {
    using namespace asb::platform;

    assert(findCompetingHapticsEngines({}).empty());
    assert(findCompetingHapticsEngines({L"explorer.exe", L"Steam.exe", L"SpaceStationService.exe"}).empty());
    assert(findCompetingHapticsEngines({L"XHaptics.exe.bak", L"XHaptics", L"my-XHaptics.exe"}).empty());

    const auto launcher = findCompetingHapticsEngines({L"explorer.exe", L"xhaptics.EXE"});
    assert(launcher == std::vector<std::string>{"XHaptics.exe"});

    const auto installed = findCompetingHapticsEngines({L"explorer.exe", L"xHaptics Engine.exe"});
    assert(installed == std::vector<std::string>{"xHaptics Engine.exe"});
    assert(findCompetingHapticsEngines({L"XHAPTICS ENGINE.EXE"}) == installed);
    assert(findCompetingHapticsEngines({L"xHaptics.exe", L"xHaptics Engine.exe.bak"}) ==
           std::vector<std::string>{"XHaptics.exe"});

    const auto both = findCompetingHapticsEngines(
        {L"X-HAPTIC-ENGINE-FUSION.EXE", L"XHaptics.exe", L"XHaptics.exe"});
    assert((both == std::vector<std::string>{"XHaptics.exe", "x-haptic-engine-fusion.exe"}));

    // BEITONG apps: each exact name, mixed case, and near-miss names that must not match.
    assert(findCompetingHapticsEngines({L"betopgame.exe"}) == std::vector<std::string>{"betopgame.exe"});
    assert(findCompetingHapticsEngines({L"BETOPGAME.EXE"}) == std::vector<std::string>{"betopgame.exe"});
    assert(findCompetingHapticsEngines({L"AiPan70.exe"}) == std::vector<std::string>{"aipan70.exe"});
    assert(findCompetingHapticsEngines({L"newaipan.EXE"}) == std::vector<std::string>{"newAIPan.exe"});
    assert(findCompetingHapticsEngines({L"betopfirmwareext.exe"}) ==
           std::vector<std::string>{"BetopFirmwareExt.exe"});
    assert(findCompetingHapticsEngines({L"betopgame.exe.bak", L"BetopFirmware.exe", L"aipan.exe",
                                        L"newAIPan", L"Betop.exe", L"my-betopgame.exe"})
               .empty());

    const auto mixed = findCompetingHapticsEngines(
        {L"aipan70.exe", L"XHaptics.exe", L"explorer.exe", L"BetopFirmwareExt.exe"});
    assert((mixed == std::vector<std::string>{"XHaptics.exe", "aipan70.exe", "BetopFirmwareExt.exe"}));

    assert(competingHapticsEnginesWarning({}).empty());
    const auto warning = competingHapticsEnginesWarning(both);
    assert(warning.rfind("WARNING: ", 0) == 0);
    assert(warning.find("XHaptics.exe, x-haptic-engine-fusion.exe") != std::string::npos);
    assert(warning.find('\n') == std::string::npos);
    assert(warning.find("Betop") == std::string::npos);

    const auto betopWarning = competingHapticsEnginesWarning(
        findCompetingHapticsEngines({L"BETOPGAME.EXE", L"newAIPan.exe"}));
    assert(betopWarning.rfind("WARNING: BEITONG Betop app is running (betopgame.exe, newAIPan.exe).", 0) == 0);
    assert(betopWarning.find("Close it") != std::string::npos);
    assert(betopWarning.find('\n') == std::string::npos);
    assert(betopWarning.find("Flydigi") == std::string::npos);

    const auto combined = competingHapticsEnginesWarning(mixed);
    assert(combined.find("XHaptics.exe)") != std::string::npos);
    assert(combined.find("\nWARNING: BEITONG Betop app is running (aipan70.exe, BetopFirmwareExt.exe).") !=
           std::string::npos);

    // The upstream bridge installed beside this fork.
    assert((findCompetingHapticsEngines({L"apexsensebridgetray.exe", L"ApexSenseBridge.EXE"}) ==
            std::vector<std::string>{"ApexSenseBridge.exe", "ApexSenseBridgeTray.exe"}));
    assert(findCompetingHapticsEngines({L"BeitongSenseBridge.exe", L"BeitongSenseBridgeTray.exe",
                                        L"ApexSenseBridgeControl.exe", L"ApexSenseBridge"})
               .empty());
    const auto upstreamWarning = competingHapticsEnginesWarning(
        findCompetingHapticsEngines({L"ApexSenseBridgeTray.exe"}));
    assert(upstreamWarning.rfind("WARNING: ApexSenseBridge is running (ApexSenseBridgeTray.exe).", 0) == 0);
    assert(upstreamWarning.find("Close it") != std::string::npos);
    assert(upstreamWarning.find('\n') == std::string::npos);

    const auto all = competingHapticsEnginesWarning(
        findCompetingHapticsEngines({L"ApexSenseBridge.exe", L"aipan70.exe", L"XHaptics.exe"}));
    const auto flydigiAt = all.find("Flydigi");
    const auto betopAt = all.find("\nWARNING: BEITONG");
    const auto upstreamAt = all.find("\nWARNING: ApexSenseBridge");
    assert(flydigiAt != std::string::npos && flydigiAt < betopAt && betopAt < upstreamAt &&
           upstreamAt != std::string::npos);
    return 0;
}
