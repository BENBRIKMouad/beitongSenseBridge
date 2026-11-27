#pragma once

#include "core/Apex4GyroValidation.h"
#include "devices/ControllerSelection.h"
#include "devices/PhysicalController.h"
#include "dualsense/Apex6HapticBridge.h"
#include "flydigi/Apex5Device.h"
#include "flydigi/Apex5Identity.h"
#include "flydigi/Apex6BatteryRefresher.h"

#include <memory>
#include <optional>
#include <string>

namespace asb {
class ApexMotionDiagnosticGuard;
class RumbleResetGuard;
class TriggerResetGuard;
}

namespace asb::dualsense {
class AdaptiveTriggerBridge;
class RumbleBridge;
}

namespace asb::flydigi {

inline constexpr std::string_view kFamilyName = "flydigi";

// APEX 4 / 5 / 6 Pro behind the device seam. APEX 4/5 translate DualSense
// trigger effects into FORCEADAPT resistance and grip rumble; APEX 6 Pro
// streams trigger vibration and native grip PCM through Apex6HapticBridge.
class FlydigiController final : public devices::PhysicalController {
public:
    explicit FlydigiController(Apex5Device device);
    ~FlydigiController() override;
    FlydigiController(const FlydigiController&) = delete;
    FlydigiController& operator=(const FlydigiController&) = delete;

    // APEX-only session steps (onboard profiles, input transport, RGB) still
    // drive the transport directly. See docs/design/device-seam.md.
    [[nodiscard]] Apex5Device& device() noexcept { return device_; }
    [[nodiscard]] std::optional<dualsense::Apex6HapticBridgeStats> apex6Stats() const;

    [[nodiscard]] std::string_view familyName() const noexcept override { return kFamilyName; }
    [[nodiscard]] devices::ControllerCaps caps() const noexcept override;
    [[nodiscard]] const HidDeviceInfo& info() const override { return device_.info(); }
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] std::string connectionName() const override;
    [[nodiscard]] std::string selectionSummary() const override;
    [[nodiscard]] std::string_view calibrationModel() const noexcept override;
    [[nodiscard]] std::optional<devices::BatteryState> battery() const override;
    void writeIdentity(std::ostream& out) const override;

    bool recoverPendingState(std::string& notice, std::string& error) override;
    void configureInput(const devices::InputTuning& tuning, std::ostream& out,
                        std::ostream& warnings) override;
    void beginInput(std::ostream& warnings) override;

    [[nodiscard]] std::unique_ptr<platform::PhysicalInputSource> openInput(
        std::optional<unsigned int> xinputIndex, std::string& error) override;
    void tuneInput(dualsense::DualSenseInputState& state) const override;
    void observeInput(const dualsense::DualSenseInputState& state, Clock::time_point now,
                      std::ostream& warnings) override;
    void beginRuntime(Clock::time_point now) override;
    void tick(Clock::time_point now, platform::PhysicalInputSource& input,
              std::ostream& warnings) override;
    [[nodiscard]] devices::BatteryTelemetry batteryTelemetry() const override;

    bool reacquire(const HidDeviceInfo& lostInterface, bool singleControllerSession,
                   const std::function<bool()>& shouldStop, std::string& error) override;
    void releaseTransport() noexcept override;
    void confirmReattached() override;

    [[nodiscard]] std::optional<devices::BaselineFailure> establishFeedbackBaseline(
        bool routeRumble) override;
    [[nodiscard]] std::optional<devices::BaselineFailure> restoreFeedbackBaseline() override;
    void createFeedback(const devices::FeedbackSettings& settings,
                        const dualsense::DualSenseInputState& initial) override;
    void releaseFeedback() noexcept override;
    void handleFeedback(const dualsense::DualSenseFeedback& feedback) override;
    void updateTriggerPositions(std::uint8_t left, std::uint8_t right) override;
    void pollFeedback() override;
    bool startFeedback(std::string& error) override;
    bool resumeFeedbackWriter(std::string& error) override;
    [[nodiscard]] bool feedbackFailed() override;
    [[nodiscard]] std::optional<devices::ControllerFailure> feedbackFailure() const override;
    void quiesceFeedback() noexcept override;
    bool resetRumble(std::string& error) override;
    bool resetTriggers(bool controllerAbsent, std::string& error) override;

    [[nodiscard]] std::string feedbackRoutingSummary() const override;
    [[nodiscard]] std::string_view routingName() const override;
    [[nodiscard]] bool rumbleRouted() const override;
    [[nodiscard]] bool usesHapticThreshold() const override;
    [[nodiscard]] std::string_view stoppedMessage() const override;
    void writeSummary(std::ostream& out, devices::SummarySection section) const override;

private:
    [[nodiscard]] bool apex4() const noexcept;
    [[nodiscard]] bool apex5() const noexcept;
    [[nodiscard]] bool apex6Pro() const noexcept;

    // Destroyed in reverse order: feedback pipeline, motion routing, queued
    // writes, rumble guard, trigger guard, then the transport.
    Apex5Device device_;
    std::optional<Apex5Identity> lastIdentity_;
    devices::InputTuning inputTuning_{};
    devices::FeedbackSettings settings_{};
    bool routeRumble_ = false;
    Apex4GyroValidation apex4GyroValidation_{};
    Clock::time_point lastBatteryRefreshAt_{Clock::now()};
    Apex6BatteryRefresher apex6BatteryRefresher_{Clock::now()};
    bool apex6BatteryRefreshDisableReported_ = false;
    std::unique_ptr<TriggerResetGuard> triggerResetOnExit_;
    std::unique_ptr<RumbleResetGuard> rumbleResetOnExit_;
    struct AsyncWriteStop {
        Apex5Device* device;
        ~AsyncWriteStop();
    } asyncWriteStop_{&device_};
    std::unique_ptr<ApexMotionDiagnosticGuard> motionRouting_;
    std::unique_ptr<dualsense::AdaptiveTriggerBridge> adaptiveBridge_;
    std::unique_ptr<dualsense::Apex6HapticBridge> apex6Bridge_;
    std::unique_ptr<dualsense::RumbleBridge> rumbleBridge_;
    std::string asyncWriteError_;
    bool apex6StopOk_ = true;
    std::string apex6StopError_;
};

// Registration entry for devices/ControllerRegistry.cpp.
[[nodiscard]] devices::ControllerFamily controllerFamily();

// The FlydigiController behind a seam controller, or nullptr for other families.
[[nodiscard]] FlydigiController* asFlydigi(devices::PhysicalController* controller) noexcept;

} // namespace asb::flydigi
