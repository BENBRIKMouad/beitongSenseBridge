#pragma once

#include "core/DeviceInfo.h"
#include "dualsense/DualSenseFeedback.h"
#include "dualsense/DualSenseInput.h"
#include "platform/PhysicalInputSource.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

// The device seam: everything the bridge session needs from one open physical
// controller, whatever its vendor. See docs/design/device-seam.md.
namespace asb::devices {

// What the session has to branch on. Per-effect translation choices (FORCEADAPT
// resistance, trigger vibration, envelope followers) stay inside the controller.
struct ControllerCaps {
    // Renders DualSense audio-haptic PCM natively, so the virtual DualSense must
    // capture the waveform (APEX 6 Pro voice coils).
    bool pcmHaptics = false;
    // Can be released and reacquired inside one session after a physical loss.
    bool reattach = false;
};

struct BatteryState {
    std::uint8_t percent = 0;
    std::uint8_t chargeState = 0;
};

// Session-wide feedback tuning. A family uses the fields that apply to it.
struct FeedbackSettings {
    bool routeRumble = false;
    bool zoneEmulation = true;
    unsigned triggerStrengthPercent = 100;
    unsigned vibrationStrengthPercent = 100;
    unsigned hapticThresholdPercent = 12;
    unsigned pcmGainPercent = 100;
    unsigned gripDuckPercent = 0;
    unsigned triggerCeilingPercent = 100;
    unsigned pcmSampleRateHz = 1000;
};

struct InputTuning {
    unsigned gyroStrengthPercent = 100;
    unsigned gyroYawStrengthPercent = 100;
};

enum class BaselineStep { Triggers, Rumble };

struct BaselineFailure {
    BaselineStep step = BaselineStep::Triggers;
    std::string error;
};

// A failure the session reports verbatim and turns into its exit code.
struct ControllerFailure {
    int exitCode = 0;
    std::string message;
};

struct BatteryTelemetry {
    std::optional<std::string> source;  // set when the controller itself reports a level
    std::uint64_t refreshes = 0;
    std::uint64_t failures = 0;
    std::uint64_t slowCalls = 0;
    std::uint64_t maximumCallMicroseconds = 0;
    bool refreshDisabled = false;
};

enum class SummarySection { Triggers, Rumble, Controller };

// Fixed levels for a pad whose trigger motors are driven separately from its
// grips (0..255 each).
struct TriggerMotorLevels {
    std::uint8_t left = 0;
    std::uint8_t right = 0;
};

// One open physical pad. It owns its HID handle, its feedback pipeline (the
// translation from DualSense output reports to its own writes) and the guards
// that put its outputs back to neutral. The session owns the virtual
// DualSense, isolation and the input loop, and never writes to the pad itself.
class PhysicalController {
public:
    using Clock = std::chrono::steady_clock;

    virtual ~PhysicalController() = default;

    // Identity --------------------------------------------------------------
    [[nodiscard]] virtual std::string_view familyName() const noexcept = 0;
    [[nodiscard]] virtual ControllerCaps caps() const noexcept = 0;
    [[nodiscard]] virtual const HidDeviceInfo& info() const = 0;
    [[nodiscard]] virtual std::string describe() const = 0;
    [[nodiscard]] virtual std::string connectionName() const = 0;
    // Model and link for the "several controllers" notice.
    [[nodiscard]] virtual std::string selectionSummary() const = 0;
    // Key into --controller-calibration ("apex4", ...), or empty when none applies.
    [[nodiscard]] virtual std::string_view calibrationModel() const noexcept { return {}; }
    [[nodiscard]] virtual std::optional<BatteryState> battery() const { return std::nullopt; }
    virtual void writeIdentity(std::ostream& out) const = 0;

    // Session preparation ---------------------------------------------------
    // Applies vendor state a crashed earlier session left pending.
    virtual bool recoverPendingState(std::string& notice, std::string& error) {
        (void)notice;
        (void)error;
        return true;
    }
    virtual void configureInput(const InputTuning& tuning, std::ostream& out,
                                std::ostream& warnings) {
        (void)tuning;
        (void)out;
        (void)warnings;
    }
    // Called once before the first openInput().
    virtual void beginInput(std::ostream& warnings) { (void)warnings; }

    // Input -----------------------------------------------------------------
    [[nodiscard]] virtual std::unique_ptr<platform::PhysicalInputSource> openInput(
        std::optional<unsigned int> xinputIndex, std::string& error) = 0;
    virtual void tuneInput(dualsense::DualSenseInputState& state) const { (void)state; }
    // Sees every fresh state in the runtime loop (after tuneInput).
    virtual void observeInput(const dualsense::DualSenseInputState& state,
                              Clock::time_point now, std::ostream& warnings) {
        (void)state;
        (void)now;
        (void)warnings;
    }
    // Starts (or restarts after a reattach) the controller's periodic work.
    virtual void beginRuntime(Clock::time_point now) { (void)now; }
    // Periodic work in the runtime loop, such as battery refresh.
    virtual void tick(Clock::time_point now, platform::PhysicalInputSource& input,
                      std::ostream& warnings) {
        (void)now;
        (void)input;
        (void)warnings;
    }
    [[nodiscard]] virtual BatteryTelemetry batteryTelemetry() const { return {}; }

    // Reattach (only called when caps().reattach) ---------------------------
    virtual bool reacquire(const HidDeviceInfo& lostInterface, bool singleControllerSession,
                           const std::function<bool()>& shouldStop, std::string& error) {
        (void)lostInterface;
        (void)singleControllerSession;
        (void)shouldStop;
        error = "this controller cannot be reattached";
        return false;
    }
    virtual void releaseTransport() noexcept {}
    virtual void confirmReattached() {}

    // Feedback --------------------------------------------------------------
    // Puts the outputs in their neutral state and arms the exit guards.
    [[nodiscard]] virtual std::optional<BaselineFailure> establishFeedbackBaseline(
        bool routeRumble) = 0;
    // Puts the outputs back in their neutral state without re-arming guards.
    [[nodiscard]] virtual std::optional<BaselineFailure> restoreFeedbackBaseline() = 0;
    // Builds the translation pipeline. Not concurrent with handleFeedback().
    virtual void createFeedback(const FeedbackSettings& settings,
                                const dualsense::DualSenseInputState& initial) = 0;
    // Drops the pipeline and stops queued writes. Not concurrent with handleFeedback().
    virtual void releaseFeedback() noexcept = 0;
    // Called from the virtual DualSense feedback thread.
    virtual void handleFeedback(const dualsense::DualSenseFeedback& feedback) = 0;
    virtual void updateTriggerPositions(std::uint8_t left, std::uint8_t right) {
        (void)left;
        (void)right;
    }
    virtual void pollFeedback() {}
    // Diagnostics only (test-rumble --lt/--rt): replaces what the pipeline renders for
    // the trigger motors with fixed levels until cleared with std::nullopt. Grips are
    // untouched, and writes still go through the controller's own writer. Returns false
    // when the pad has no trigger motors of its own (the default).
    virtual bool setTriggerMotorOverride(std::optional<TriggerMotorLevels> levels) {
        (void)levels;
        return false;
    }
    // Starts writers and streams; on failure, error is the complete message.
    virtual bool startFeedback(std::string& error) = 0;
    // Restarts the writer after a reattach; error is the raw cause.
    virtual bool resumeFeedbackWriter(std::string& error) {
        (void)error;
        return true;
    }
    // Polled by the runtime loop; true once a write has failed.
    [[nodiscard]] virtual bool feedbackFailed() = 0;
    [[nodiscard]] virtual std::optional<ControllerFailure> feedbackFailure() const = 0;
    // After the virtual DualSense has closed: stop translating and writing.
    virtual void quiesceFeedback() noexcept = 0;
    virtual bool resetRumble(std::string& error) = 0;
    // On failure, error is the complete message.
    virtual bool resetTriggers(bool controllerAbsent, std::string& error) = 0;

    // Reporting -------------------------------------------------------------
    [[nodiscard]] virtual std::string feedbackRoutingSummary() const = 0;
    [[nodiscard]] virtual std::string_view routingName() const = 0;
    [[nodiscard]] virtual bool rumbleRouted() const = 0;
    [[nodiscard]] virtual bool usesHapticThreshold() const = 0;
    [[nodiscard]] virtual std::string_view stoppedMessage() const = 0;
    virtual void writeSummary(std::ostream& out, SummarySection section) const {
        (void)out;
        (void)section;
    }
};

} // namespace asb::devices
