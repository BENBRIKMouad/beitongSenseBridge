#include "platform/CompetingHapticsEngines.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace asb::platform {
namespace {

struct KnownEngine {
    std::wstring_view executable;
    std::string_view name;
};

constexpr std::array<KnownEngine, 3> kKnownEngines{{
    {L"xHaptics Engine.exe", "xHaptics Engine.exe"},
    {L"XHaptics.exe", "XHaptics.exe"},
    {L"x-haptic-engine-fusion.exe", "x-haptic-engine-fusion.exe"},
}};

// BEITONG's apps hold the controller and send vibration; some also write
// controller settings to flash. Same matching rules as kKnownEngines.
constexpr std::array<KnownEngine, 4> kKnownBetopApps{{
    {L"betopgame.exe", "betopgame.exe"},
    {L"aipan70.exe", "aipan70.exe"},
    {L"newAIPan.exe", "newAIPan.exe"},
    {L"BetopFirmwareExt.exe", "BetopFirmwareExt.exe"},
}};

wchar_t lowerAscii(wchar_t value) noexcept {
    return value >= L'A' && value <= L'Z' ? static_cast<wchar_t>(value - L'A' + L'a') : value;
}

bool equalsIgnoreCase(std::wstring_view left, std::wstring_view right) noexcept {
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(),
                      [](wchar_t a, wchar_t b) { return lowerAscii(a) == lowerAscii(b); });
}

template <std::size_t N>
void appendRunning(const std::vector<std::wstring>& runningExecutables,
                   const std::array<KnownEngine, N>& known, std::vector<std::string>& found) {
    for (const auto& engine : known) {
        const bool running = std::any_of(
            runningExecutables.begin(), runningExecutables.end(),
            [&engine](const std::wstring& name) {
                return equalsIgnoreCase(name, engine.executable);
            });
        if (running) found.emplace_back(engine.name);
    }
}

bool isBetopApp(const std::string& name) noexcept {
    return std::any_of(kKnownBetopApps.begin(), kKnownBetopApps.end(),
                       [&name](const KnownEngine& app) { return name == app.name; });
}

} // namespace

std::vector<std::string> findCompetingHapticsEngines(
    const std::vector<std::wstring>& runningExecutables) {
    std::vector<std::string> found;
    appendRunning(runningExecutables, kKnownEngines, found);
    appendRunning(runningExecutables, kKnownBetopApps, found);
    return found;
}

std::string competingHapticsEnginesWarning(const std::vector<std::string>& engines) {
    std::string flydigi;
    std::string betop;
    for (const auto& engine : engines) {
        std::string& list = isBetopApp(engine) ? betop : flydigi;
        if (!list.empty()) list += ", ";
        list += engine;
    }
    std::string warning;
    if (!flydigi.empty()) {
        warning = "WARNING: Flydigi X-Haptics is running (" + flydigi +
                  "). It can send haptic frames to the same controller and compete with "
                  "BeitongSenseBridge. Close it before a bridge session if vibration or triggers "
                  "behave erratically.";
    }
    if (!betop.empty()) {
        if (!warning.empty()) warning += '\n';
        warning += "WARNING: BEITONG Betop app is running (" + betop +
                   "). It holds the controller and can send vibration to it while "
                   "BeitongSenseBridge runs, and it can write controller settings to flash. "
                   "Close it before a bridge session.";
    }
    return warning;
}

} // namespace asb::platform
