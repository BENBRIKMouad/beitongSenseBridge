#include "platform/CompetingHapticsEngines.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace asb::platform {
namespace {

// Programs that drive the same controller while a bridge session runs. Each
// group names its executables (matched case-insensitively, exact name) and the
// warning printed when any of them is found: "<lead> (<found apps>). <advice>"
// Unused executable slots stay empty.
struct CompetingGroup {
    std::array<std::string_view, 4> executables;
    std::string_view lead;
    std::string_view advice;
};

constexpr std::array<CompetingGroup, 3> kGroups{{
    {{"xHaptics Engine.exe", "XHaptics.exe", "x-haptic-engine-fusion.exe"},
     "WARNING: Flydigi X-Haptics is running",
     "It can send haptic frames to the same controller and compete with BeitongSenseBridge. "
     "Close it before a bridge session if vibration or triggers behave erratically."},
    // BEITONG's apps hold the controller and send vibration; some also write
    // controller settings to flash.
    {{"betopgame.exe", "aipan70.exe", "newAIPan.exe", "BetopFirmwareExt.exe"},
     "WARNING: BEITONG Betop app is running",
     "It holds the controller and can send vibration to it while BeitongSenseBridge runs, "
     "and it can write controller settings to flash. Close it before a bridge session."},
    // The upstream bridge can be installed beside this fork. Both use HidHide and
    // a virtual DualSense, and their session locks do not see each other.
    {{"ApexSenseBridge.exe", "ApexSenseBridgeTray.exe"},
     "WARNING: ApexSenseBridge is running",
     "It drives the same controllers and HidHide, so running both bridges can hide your "
     "controller or double its feedback. Close it before a bridge session."},
}};

wchar_t lowerAscii(wchar_t value) noexcept {
    return value >= L'A' && value <= L'Z' ? static_cast<wchar_t>(value - L'A' + L'a') : value;
}

bool equalsIgnoreCase(std::wstring_view left, std::string_view right) noexcept {
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(), [](wchar_t a, char b) {
               return lowerAscii(a) == lowerAscii(static_cast<wchar_t>(b));
           });
}

const CompetingGroup* groupOf(const std::string& executable) noexcept {
    for (const auto& group : kGroups) {
        for (const auto name : group.executables) {
            if (!name.empty() && name == executable) return &group;
        }
    }
    return nullptr;
}

} // namespace

std::vector<std::string> findCompetingHapticsEngines(
    const std::vector<std::wstring>& runningExecutables) {
    std::vector<std::string> found;
    for (const auto& group : kGroups) {
        for (const auto name : group.executables) {
            if (name.empty()) continue;
            const bool running = std::any_of(
                runningExecutables.begin(), runningExecutables.end(),
                [name](const std::wstring& candidate) { return equalsIgnoreCase(candidate, name); });
            if (running) found.emplace_back(name);
        }
    }
    return found;
}

std::string competingHapticsEnginesWarning(const std::vector<std::string>& engines) {
    std::string warning;
    for (const auto& group : kGroups) {
        std::string apps;
        for (const auto& engine : engines) {
            if (groupOf(engine) != &group) continue;
            if (!apps.empty()) apps += ", ";
            apps += engine;
        }
        if (apps.empty()) continue;
        if (!warning.empty()) warning += '\n';
        warning += std::string(group.lead) + " (" + apps + "). " + std::string(group.advice);
    }
    return warning;
}

} // namespace asb::platform
