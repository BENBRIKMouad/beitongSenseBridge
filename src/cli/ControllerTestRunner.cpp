#include "cli/ControllerTestRunner.h"

#include "betop/BetopController.h"
#include "dualsense/Apex6TriggerEffect.h"
#include "dualsense/DualSenseFeedback.h"
#include "dualsense/DualSenseInput.h"

#include <algorithm>
#include <cstdio>
#include <thread>
#include <vector>

namespace asb::cli {
namespace {

constexpr std::uint8_t kCompatibleRumbleEnable = 0x01;
constexpr std::uint8_t kLeftTriggerEnable = 0x08;
constexpr std::uint8_t kRightTriggerEnable = 0x04;
constexpr auto kSlice = std::chrono::milliseconds(10);

std::string hexId(std::uint16_t value) {
    char text[8];
    std::snprintf(text, sizeof(text), "%04X", static_cast<unsigned>(value));
    return text;
}

std::string usingLine(const devices::PhysicalController& controller) {
    const auto& info = controller.info();
    return "Using: " + controller.describe() + " (" + hexId(info.vendorId) + ':' +
           hexId(info.productId) + ")\n";
}

// Puts the pipeline down on every exit path that did not finish normally.
class FeedbackScope {
public:
    explicit FeedbackScope(devices::PhysicalController& controller) : controller_(controller) {}
    ~FeedbackScope() {
        if (!finished_) {
            controller_.quiesceFeedback();
            controller_.releaseFeedback();
        }
    }
    FeedbackScope(const FeedbackScope&) = delete;
    FeedbackScope& operator=(const FeedbackScope&) = delete;
    void finish() noexcept { finished_ = true; }

private:
    devices::PhysicalController& controller_;
    bool finished_ = false;
};

struct SessionPlan {
    bool routeRumble = false;
    int failureCode = 4;
    int resetFailureCode = 5;
    std::chrono::milliseconds duration{0};
    // Before the writer starts (override hooks); false stops with `error`.
    std::function<bool(devices::PhysicalController&, std::string& error)> prepare;
    // Right after the writer starts: the synthetic DualSense reports.
    std::function<void(devices::PhysicalController&)> apply;
    // Every slice while running.
    std::function<void(devices::PhysicalController&, std::chrono::milliseconds elapsed)> tick;
};

int runSession(devices::PhysicalController& controller, const SessionPlan& plan,
               const TestRunEnvironment& environment) {
    auto& out = *environment.out;
    auto& err = *environment.err;
    const auto stopRequested = [&] {
        return environment.stopRequested && environment.stopRequested();
    };

    if (plan.duration.count() == 0) {
        err << "This test needs a bounded --seconds duration on " << controller.familyName()
            << " controllers.\n";
        return plan.failureCode;
    }
    if (const auto failure = controller.establishFeedbackBaseline(plan.routeRumble)) {
        err << "Could not establish a stopped motor baseline: " << failure->error << '\n';
        return plan.failureCode;
    }
    devices::FeedbackSettings settings{};
    settings.routeRumble = plan.routeRumble;
    controller.createFeedback(settings, dualsense::DualSenseInputState{});
    FeedbackScope scope(controller);

    std::string error;
    if (plan.prepare && !plan.prepare(controller, error)) {
        err << error << '\n';
        return plan.failureCode;
    }
    if (!controller.startFeedback(error)) {
        err << error << '\n';
        return plan.failureCode;
    }
    if (plan.apply) plan.apply(controller);

    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        if (elapsed >= plan.duration || stopRequested() || controller.feedbackFailed()) break;
        if (plan.tick) plan.tick(controller, elapsed);
        std::this_thread::sleep_for(kSlice);
    }

    // Capture a mid-run failure before the reset below clears it.
    std::optional<devices::ControllerFailure> runFailure;
    if (controller.feedbackFailed()) runFailure = controller.feedbackFailure();

    controller.quiesceFeedback();
    std::string rumbleError;
    std::string triggerError;
    const bool rumbleStopped = controller.resetRumble(rumbleError);
    const bool triggersReset = controller.resetTriggers(false, triggerError);
    controller.releaseFeedback();
    scope.finish();

    if (!rumbleStopped || !triggersReset) {
        err << "WARNING: automatic motor stop failed:";
        if (!rumbleStopped) err << " rumble=" << rumbleError;
        if (!triggersReset) err << " triggers=" << triggerError;
        err << "\nPower-cycle the controller before continuing.\n";
        return plan.resetFailureCode;
    }
    if (runFailure) {
        err << runFailure->message << '\n';
        return plan.failureCode;
    }
    out << controller.stoppedMessage();
    return 0;
}

std::optional<dualsense::Apex6TestEffect> effectForMode(std::string_view mode) {
    using dualsense::Apex6TestEffect;
    if (mode == "normal" || mode == "off" || mode == "clear") return Apex6TestEffect::Off;
    if (mode == "weapon" || mode == "break" || mode == "sniper" || mode == "snap") {
        return Apex6TestEffect::Weapon;
    }
    if (mode == "vibration" || mode == "rattle" || mode == "recoil") {
        return Apex6TestEffect::Vibration;
    }
    if (mode == "bow") return Apex6TestEffect::Bow;
    if (mode == "resistance" || mode == "feedback") return Apex6TestEffect::Resistance;
    return std::nullopt;
}

} // namespace

int runControllerRumbleTest(devices::PhysicalController& controller,
                            const RumbleTestOptions& options,
                            const TestRunEnvironment& environment) {
    auto& out = *environment.out;
    out << usingLine(controller);

    SessionPlan plan;
    plan.routeRumble = true;
    plan.failureCode = 12;
    plan.resetFailureCode = 12;
    plan.duration = options.duration;
    const bool pinTriggers = options.triggerLeft || options.triggerRight;
    if (pinTriggers) {
        plan.prepare = [&](devices::PhysicalController& pad, std::string& error) {
            const devices::TriggerMotorLevels levels{options.triggerLeft.value_or(0),
                                                     options.triggerRight.value_or(0)};
            if (pad.setTriggerMotorOverride(levels)) return true;
            error = "--lt/--rt need trigger motors; this controller has none.";
            return false;
        };
    }
    plan.apply = [&](devices::PhysicalController& pad) {
        dualsense::DualSenseFeedback report{};
        report.kind = dualsense::FeedbackKind::HidOutput;
        report.enableBits1 = kCompatibleRumbleEnable;
        report.rumbleLeft = options.gripLeft;
        report.rumbleRight = options.gripRight;
        pad.handleFeedback(report);
    };

    out << "Applying vibration (grip L=" << static_cast<unsigned>(options.gripLeft)
        << ", R=" << static_cast<unsigned>(options.gripRight);
    if (pinTriggers) {
        out << ", trigger LT=" << static_cast<unsigned>(options.triggerLeft.value_or(0))
            << ", RT=" << static_cast<unsigned>(options.triggerRight.value_or(0));
    }
    out << ") for " << options.duration.count() / 1000.0 << "s...\n";
    return runSession(controller, plan, environment);
}

int runControllerTriggerTest(devices::PhysicalController& controller,
                             const TriggerTestOptions& options,
                             const TestRunEnvironment& environment) {
    auto& out = *environment.out;
    auto& err = *environment.err;
    out << usingLine(controller);

    // A weapon preset is a named DualSense effect. It goes through the controller's own
    // translation (a KP70C turns it into a live 0x56 trigger effect; the KP70 family renders it
    // on its trigger motors). Rhythmic trains are sent as vibration at the preset's own fire rate
    // (machinegun: 11 shots/s), everything else as a weapon break.
    std::optional<dualsense::Apex6TestEffect> effect;
    unsigned fireRateHz = 0;
    if (const auto preset = dualsense::apex6WeaponPresetFromName(options.mode)) {
        effect = dualsense::apex6WeaponPresetIsTrain(*preset)
                     ? dualsense::Apex6TestEffect::Vibration
                     : dualsense::Apex6TestEffect::Weapon;
        fireRateHz = dualsense::apex6WeaponPresetShotsPerSecond(*preset);
    } else {
        effect = effectForMode(options.mode);
    }
    if (!effect) {
        err << "Unknown trigger mode '" << options.mode
            << "'. Use resistance, weapon, vibration, bow, normal or a weapon preset "
               "(machinegun rifle smg lmg pistol shotgun sniperrifle sword blade dagger axe club).\n";
        return 1;
    }

    const bool left = options.side == "lt" || options.side == "left" || options.side == "l2";
    const bool right = options.side == "rt" || options.side == "right" || options.side == "r2";
    const bool useLeft = left || !right;
    const bool useRight = right || !left;
    auto bytes = dualsense::makeApex6TestTriggerEffect(*effect, options.level, options.start, options.force);
    // The generic test vibration is a 130 Hz buzz; a rapid-fire preset plays at its fire rate instead.
    if (fireRateHz != 0 && bytes[0] == 0x26) bytes[9] = static_cast<std::uint8_t>(fireRateHz);

    SessionPlan plan;
    plan.routeRumble = false;
    plan.failureCode = 4;
    plan.resetFailureCode = 5;
    plan.duration = options.duration;
    plan.apply = [&](devices::PhysicalController& pad) {
        dualsense::DualSenseFeedback report{};
        report.kind = dualsense::FeedbackKind::HidOutput;
        if (useLeft) {
            report.enableBits1 = static_cast<std::uint8_t>(report.enableBits1 | kLeftTriggerEnable);
            report.leftTriggerEffect = bytes;
        }
        if (useRight) {
            report.enableBits1 = static_cast<std::uint8_t>(report.enableBits1 | kRightTriggerEnable);
            report.rightTriggerEffect = bytes;
        }
        pad.handleFeedback(report);
    };
    // Nobody is pressing the trigger during a CLI test: a scripted travel stands in
    // for the finger, so position-dependent effects (resistance, weapon, bow) play.
    plan.tick = [](devices::PhysicalController& pad, std::chrono::milliseconds elapsed) {
        const auto position =
            dualsense::apex6TestSweepPosition(static_cast<std::uint64_t>(elapsed.count()));
        pad.updateTriggerPositions(position, position);
    };

    out << "Applying " << options.mode << " (level " << options.level << ") on " << options.side
        << " for " << options.duration.count() / 1000.0 << "s, with a scripted trigger sweep...\n";
    return runSession(controller, plan, environment);
}

int runControllerClear(devices::PhysicalController& controller,
                       const TestRunEnvironment& environment) {
    if (const auto failure = controller.restoreFeedbackBaseline()) {
        *environment.err << "Error while clearing " << controller.familyName()
                         << " outputs: " << failure->error << '\n';
        return 4;
    }
    *environment.out << controller.stoppedMessage();
    return 0;
}

std::optional<int> refuseOnBetop(std::span<const devices::ControllerFamily> families,
                                 std::optional<std::size_t> requestedIndex,
                                 std::string_view reason,
                                 std::ostream& err) {
    std::string ignored;
    const auto candidates = devices::findControllerCandidates(families, ignored);
    const auto isBetop = [](const devices::ControllerCandidate& candidate) {
        return candidate.family && candidate.family->name == betop::kFamilyName;
    };
    bool refuse = false;
    if (requestedIndex) {
        refuse = *requestedIndex < candidates.size() && isBetop(candidates[*requestedIndex]);
    } else {
        // Without an index the APEX-only commands pick the only APEX; they refuse
        // only when no APEX is there and a Betop is.
        const auto betopCount = static_cast<std::size_t>(
            std::count_if(candidates.begin(), candidates.end(), isBetop));
        refuse = betopCount > 0 && betopCount == candidates.size();
    }
    if (!refuse) return std::nullopt;
    err << "not supported on Betop KP70: " << reason << "\n";
    return kExitUnsupportedOnBetop;
}

} // namespace asb::cli
