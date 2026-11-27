#pragma once

#include "devices/ControllerSelection.h"
#include "devices/PhysicalController.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>

// Hardware test commands for controllers that are not Flydigi: they open the pad
// through the device seam and feed synthetic DualSense output reports through
// the controller's own translation pipeline, so a test exercises the same path a
// game does. See docs/design/device-seam.md ("CLI commands").
namespace asb::cli {

// "not supported on Betop KP70": the command only exists for APEX hardware.
inline constexpr int kExitUnsupportedOnBetop = 15;

struct TestRunEnvironment {
    std::function<bool()> stopRequested;
    std::ostream* out = nullptr;
    std::ostream* err = nullptr;
};

struct RumbleTestOptions {
    std::uint8_t gripLeft = 48;
    std::uint8_t gripRight = 32;
    // Pins the trigger motors (Betop only); unset leaves them to the pipeline (off).
    std::optional<std::uint8_t> triggerLeft;
    std::optional<std::uint8_t> triggerRight;
    std::chrono::milliseconds duration{1000};
};

struct TriggerTestOptions {
    std::string side = "both";  // lt|left|l2, rt|right|r2, anything else: both
    std::string mode = "resistance";
    unsigned level = 2;         // 1..4
    std::optional<std::uint8_t> start;
    std::optional<std::uint8_t> force;
    std::chrono::milliseconds duration{2000};
};

// Exit codes follow the APEX commands: 12 rumble failure, 4 write failure, 5
// reset failure, 1 bad argument. Motors always end at zero, including on error and
// when stopRequested fires (Ctrl+C).
[[nodiscard]] int runControllerRumbleTest(devices::PhysicalController& controller,
                                          const RumbleTestOptions& options,
                                          const TestRunEnvironment& environment);
[[nodiscard]] int runControllerTriggerTest(devices::PhysicalController& controller,
                                           const TriggerTestOptions& options,
                                           const TestRunEnvironment& environment);
// Puts every output back to neutral.
[[nodiscard]] int runControllerClear(devices::PhysicalController& controller,
                                     const TestRunEnvironment& environment);

// For commands that only exist for APEX hardware: when the pad the command
// would select is a Betop, prints "not supported on Betop KP70: <reason>" and
// returns kExitUnsupportedOnBetop. Only enumerates; opens nothing. An index that
// selects an APEX (or nothing) returns nullopt and leaves the command alone.
[[nodiscard]] std::optional<int> refuseOnBetop(
    std::span<const devices::ControllerFamily> families,
    std::optional<std::size_t> requestedIndex, std::string_view reason,
    std::ostream& err);

} // namespace asb::cli
