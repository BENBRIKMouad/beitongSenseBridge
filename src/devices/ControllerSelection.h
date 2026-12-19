#pragma once

#include "core/DeviceInfo.h"
#include "devices/PhysicalController.h"
#include "dualsense/FeedbackRouter.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace asb::devices {

// How a controller family plugs in: enumerate its vendor interfaces, then open
// and verify one. Families are listed in devices/ControllerRegistry.cpp.
struct ControllerFamily {
    std::string_view name;
    // Candidate interfaces in the order the family prefers them.
    std::function<std::vector<HidDeviceInfo>(std::string& error)> findCandidates;
    // Opens and identity-checks one candidate. Sets identityUnanswered when the
    // interface opened but never answered the identity request.
    std::function<std::unique_ptr<PhysicalController>(
        const HidDeviceInfo& info, const std::function<bool()>& shouldStop,
        std::string& error, bool& identityUnanswered)> open;
};

struct ControllerCandidate {
    const ControllerFamily* family = nullptr;
    HidDeviceInfo info;
};

enum class ControllerOpenFailure {
    Other,
    IdentityUnanswered,
};

struct ControllerSelection {
    std::size_t candidates = 0;
    std::size_t selected = 0;
};

inline constexpr std::string_view kNoControllerCandidates =
    "No APEX 4/5/6 vendor HID interface found. For Apex 4, use USB or "
    "the 2.4 GHz dongle in DInput mode; for Apex 5, wake the controller. "
    "No Betop KP70/KP70C was found either: connect its cable or its dongle and turn the pad on.";

[[nodiscard]] std::string severalControllersError(std::size_t count);

// Candidates of every family, family by family in registration order.
[[nodiscard]] std::vector<ControllerCandidate> findControllerCandidates(
    std::span<const ControllerFamily> families, std::string& error);

// Opens the requested candidate index, or the only candidate when none is requested.
[[nodiscard]] std::unique_ptr<PhysicalController> openControllerAt(
    std::span<const ControllerFamily> families, std::optional<std::size_t> requested,
    const std::function<bool()>& shouldStop, std::string& error,
    ControllerOpenFailure& failure);

// Opens the first candidate, in list order, that passes its identity check.
[[nodiscard]] std::unique_ptr<PhysicalController> openFirstVerifiedController(
    std::span<const ControllerFamily> families, const std::function<bool()>& shouldStop,
    std::string& error, ControllerOpenFailure& failure, ControllerSelection& selection);

// Routes virtual DualSense output reports into the controller, then into an
// optional extra sink. The controller must outlive the router attachment.
[[nodiscard]] dualsense::FeedbackRouter::Sink feedbackSinkFor(
    PhysicalController& controller, dualsense::FeedbackRouter::Sink also = {});

} // namespace asb::devices
