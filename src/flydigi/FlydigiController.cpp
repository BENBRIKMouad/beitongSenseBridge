#include "flydigi/FlydigiController.h"

#include "cli/BridgeTelemetry.h"
#include "cli/PhysicalReattach.h"
#include "core/ApexMotionDiagnosticGuard.h"
#include "core/RumbleResetGuard.h"
#include "core/TriggerResetGuard.h"
#include "diagnostics/HidDiagnostics.h"
#include "dualsense/AdaptiveTriggerBridge.h"
#include "dualsense/AdaptiveTriggerTranslation.h"
#include "dualsense/RumbleBridge.h"
#include "flydigi/Apex4Input.h"
#include "flydigi/Apex4Protocol.h"
#include "flydigi/Apex4WritePacing.h"
#include "platform/PhysicalControllerIsolation.h"
#include "platform/PhysicalInputSource.h"

#include <iomanip>
#include <iostream>
#include <utility>

namespace asb::flydigi {

FlydigiController::AsyncWriteStop::~AsyncWriteStop() {
    if (device) device->stopAsyncWrites();
}

FlydigiController::FlydigiController(Apex5Device device)
    : device_(std::move(device)), lastIdentity_(device_.identity()) {}

FlydigiController::~FlydigiController() = default;

// The model is fixed when the controller is verified: a reattach refuses a
// different model, and a failed reattach must not change the session's path.
bool FlydigiController::apex4() const noexcept {
    return lastIdentity_ && lastIdentity_->isApex4();
}

bool FlydigiController::apex5() const noexcept {
    return lastIdentity_ && lastIdentity_->isApex5();
}

bool FlydigiController::apex6Pro() const noexcept {
    return lastIdentity_ && lastIdentity_->isApex6();
}

std::optional<dualsense::Apex6HapticBridgeStats> FlydigiController::apex6Stats() const {
    if (!apex6Bridge_) return std::nullopt;
    return apex6Bridge_->stats();
}

devices::ControllerCaps FlydigiController::caps() const noexcept {
    devices::ControllerCaps caps{};
    caps.pcmHaptics = apex6Pro();
    caps.reattach = !apex6Pro() && lastIdentity_.has_value();
    return caps;
}

std::string FlydigiController::describe() const {
    return device_.identity()->describe();
}

std::string FlydigiController::connectionName() const {
    return std::string(device_.identity()->connectionName());
}

std::string FlydigiController::selectionSummary() const {
    if (!device_.identity()) return "APEX";
    return device_.identity()->describe() + " over " +
           (device_.identity()->isWired() ? "USB cable" : "2.4 GHz dongle");
}

std::string_view FlydigiController::calibrationModel() const noexcept {
    return apex4() ? "apex4" : apex5() ? "apex5" : apex6Pro() ? "apex6" : "";
}

std::optional<devices::BatteryState> FlydigiController::battery() const {
    if (!device_.identity()) return std::nullopt;
    return devices::BatteryState{device_.identity()->batteryPercent(),
                                 device_.identity()->chargeState()};
}

void FlydigiController::writeIdentity(std::ostream& out) const {
    const auto& identity = device_.identity();
    out << "Verified: " << identity->describe() << '\n'
        << "Connection: " << (identity->isWired() ? "wired" : "dongle")
        << " (raw " << static_cast<unsigned int>(identity->connectionTypeRaw()) << ")\n";
    if (identity->hasBatteryLevel()) {
        out << "Battery level: "
            << static_cast<unsigned int>(identity->batteryLevel())
            << " (" << static_cast<unsigned int>(identity->batteryPercent()) << "%)"
            << (identity->isCharging() ? " (charging)" : "") << '\n';
    } else if (identity->isApex6()) {
        out << "Battery level: not reported by the controller\n";
    }
    out << "Adaptive triggers: ";
    const auto apex4Capability = classifyApex4TriggerInterface(device_.info());
    if (apex4Capability == Apex4TriggerInterfaceCapability::Degraded32Byte) {
        out << "partial (degraded 32-byte Apex 4 interface; LT may work, RT unavailable)\n"
            << "Action: reconnect the controller/receiver until this command reports "
               "the full 64-byte Apex 4 interface.\n";
    } else if (apex4Capability == Apex4TriggerInterfaceCapability::Full64Byte) {
        out << "yes (full 64-byte Apex 4 interface)\n";
    } else {
        out << (identity->supportsAdaptiveTriggers() ? "yes" : "no") << '\n';
    }
    out << "Realtime voice-coil haptics: "
        << (identity->supportsRealtimeHaptics() ? "yes" : "no") << '\n';
}

bool FlydigiController::recoverPendingState(std::string& notice, std::string& error) {
    return platform::TemporaryPhysicalControllerIsolation::applyDeferredApexRestore(
        device_, notice, error);
}

void FlydigiController::configureInput(const devices::InputTuning& tuning,
                                       std::ostream& out, std::ostream& warnings) {
    inputTuning_ = tuning;
    const auto apex4TriggerCapability = classifyApex4TriggerInterface(device_.info());
    if (apex4()) {
        const auto capabilityName =
            apex4TriggerCapability == Apex4TriggerInterfaceCapability::Full64Byte
                ? "full"
                : apex4TriggerCapability == Apex4TriggerInterfaceCapability::Degraded32Byte
                      ? "degraded"
                      : "unknown";
        out << "Apex 4 trigger interface: output_report_length="
            << device_.info().outputReportLength
            << ", capability=" << capabilityName << '\n'
            << "Apex 4 gyro tuning: overall="
            << tuning.gyroStrengthPercent << "%, yaw="
            << tuning.gyroYawStrengthPercent << "%\n";
    }
    if (apex4TriggerCapability == Apex4TriggerInterfaceCapability::Degraded32Byte) {
        warnings
            << "Warning: this Apex 4 is exposing the degraded 32-byte vendor "
               "identity. LT may work while RT is unavailable even when HID "
               "writes succeed. Reconnect the controller/receiver until "
               "'identify' reports the full 64-byte trigger interface.\n";
    }
}

void FlydigiController::beginInput(std::ostream& warnings) {
    constexpr bool kApex6MotionRouting = true;
    if (apex6Pro() && kApex6MotionRouting) {
        motionRouting_ = std::make_unique<ApexMotionDiagnosticGuard>(device_);
        std::string motionError;
        if (!motionRouting_->enable(motionError)) {
            warnings << "Warning: Apex 6 motion input is unavailable: "
                     << motionError << '\n';
        }
    }
}

std::unique_ptr<platform::PhysicalInputSource> FlydigiController::openInput(
    std::optional<unsigned int> xinputIndex, std::string& error) {
    return platform::openPhysicalInputSource(device_.info(), xinputIndex, error);
}

void FlydigiController::tuneInput(dualsense::DualSenseInputState& state) const {
    if (apex4()) {
        tuneApex4Gyroscope(state, inputTuning_.gyroStrengthPercent,
                           inputTuning_.gyroYawStrengthPercent);
    }
}

void FlydigiController::observeInput(const dualsense::DualSenseInputState& state,
                                     Clock::time_point now, std::ostream& warnings) {
    if (apex4() && apex4GyroValidation_.observe(state, now)) {
        warnings << "WARNING: [bridge] APEX 4 motion sensors have reported no data yet. "
                 << "DualSense gyro aiming needs the gyro enabled in the active "
                 << "Flydigi Space Station profile (Gyro tab); motion data is only "
                 << "sent while that gyro is active.\n";
    }
}

void FlydigiController::beginRuntime(Clock::time_point now) {
    lastBatteryRefreshAt_ = now;
    apex6BatteryRefresher_.reset(now);
}

void FlydigiController::tick(Clock::time_point now, platform::PhysicalInputSource& input,
                             std::ostream& warnings) {
    constexpr auto kBatteryRefreshInterval = std::chrono::seconds(15);
    constexpr bool kApex6PeriodicBatteryRefresh = true;
    if (device_.identity() && device_.identity()->isApex5() &&
        now - lastBatteryRefreshAt_ >= kBatteryRefreshInterval) {
        lastBatteryRefreshAt_ = now;
        std::string refreshError;
        (void)device_.requestBatteryRefresh(refreshError);
    }
    if (kApex6PeriodicBatteryRefresh && device_.identity() && device_.identity()->isApex6()) {
        if (const auto reading = apex6BatteryRefresher_.tick(device_, now);
            reading && reading->hasBatteryLevel()) {
            input.setBatteryState(reading->batteryPercent(), reading->chargeState());
        }
        if (!apex6BatteryRefreshDisableReported_ &&
            apex6BatteryRefresher_.disabledReason() != Apex6BatteryRefreshDisabled::None) {
            apex6BatteryRefreshDisableReported_ = true;
            warnings << "Apex 6 battery refresh switched off for this session: "
                     << describeApex6BatteryRefreshDisabled(
                            apex6BatteryRefresher_.disabledReason())
                     << ".\n";
        }
    }
}

devices::BatteryTelemetry FlydigiController::batteryTelemetry() const {
    devices::BatteryTelemetry telemetry{};
    const auto& batteryIdentity = device_.identity();
    if (batteryIdentity && batteryIdentity->hasBatteryLevel()) {
        telemetry.source = batteryIdentity->isApex6() ? "apex6" : "apex5";
    }
    const auto& stats = apex6BatteryRefresher_.stats();
    telemetry.refreshes = stats.replies;
    telemetry.failures = stats.failures + stats.timeouts;
    telemetry.slowCalls = stats.slowCalls;
    telemetry.maximumCallMicroseconds = stats.maximumCallMicroseconds;
    telemetry.refreshDisabled =
        apex6BatteryRefresher_.disabledReason() != Apex6BatteryRefreshDisabled::None;
    return telemetry;
}

bool FlydigiController::reacquire(const HidDeviceInfo& lostInterface,
                                  bool singleControllerSession,
                                  const std::function<bool()>& shouldStop,
                                  std::string& error) {
    std::string findError;
    const auto candidates = Apex5Device::findCandidates(findError);
    const auto selected = cli::selectReturningController(
        lostInterface, candidates, singleControllerSession);
    if (!selected) {
        error = findError.empty() ? "the controller is not visible yet" : findError;
        return false;
    }
    if (!device_.reopen(candidates[*selected], error)) return false;
    if (!device_.verifyIdentity(error, shouldStop)) {
        device_.closeTransport();
        return false;
    }
    const auto& returned = *device_.identity();
    if (lastIdentity_ &&
        !cli::sameControllerFamily(lastIdentity_->isApex4(), lastIdentity_->isApex5(),
                                   returned.isApex4(), returned.isApex5())) {
        error = "a different APEX model answered on the returning interface";
        device_.closeTransport();
        return false;
    }
    return true;
}

void FlydigiController::releaseTransport() noexcept {
    device_.closeTransport();
}

void FlydigiController::confirmReattached() {
    lastIdentity_ = device_.identity();
}

std::optional<devices::BaselineFailure> FlydigiController::establishFeedbackBaseline(
    bool routeRumble) {
    routeRumble_ = routeRumble;
    std::string error;
    if (!apex6Pro()) {
        if (!device_.clearAll(error)) {
            return devices::BaselineFailure{devices::BaselineStep::Triggers, std::move(error)};
        }
        triggerResetOnExit_ = std::make_unique<TriggerResetGuard>(device_);
    }
    if (routeRumble_ && !apex6Pro()) {
        if (!device_.stopRumble(error)) {
            return devices::BaselineFailure{devices::BaselineStep::Rumble, std::move(error)};
        }
        rumbleResetOnExit_ = std::make_unique<RumbleResetGuard>(device_);
    }
    return std::nullopt;
}

std::optional<devices::BaselineFailure> FlydigiController::restoreFeedbackBaseline() {
    std::string error;
    if (!apex6Pro() && !device_.clearAll(error)) {
        return devices::BaselineFailure{devices::BaselineStep::Triggers, std::move(error)};
    }
    if (routeRumble_ && !apex6Pro() && !device_.stopRumble(error)) {
        return devices::BaselineFailure{devices::BaselineStep::Rumble, std::move(error)};
    }
    return std::nullopt;
}

void FlydigiController::createFeedback(const devices::FeedbackSettings& settings,
                                       const dualsense::DualSenseInputState& initial) {
    settings_ = settings;
    haptics::HapticConfig hapticConfig{};
    hapticConfig.activationThreshold =
        static_cast<double>(settings.hapticThresholdPercent) / 100.0;
    if (!apex6Pro()) {
        adaptiveBridge_ = std::make_unique<dualsense::AdaptiveTriggerBridge>(
            device_, settings.triggerStrengthPercent, settings.zoneEmulation);
        adaptiveBridge_->setZoneUnits(dualsense::productionZoneUnits());
    } else {
        apex6Bridge_ = std::make_unique<dualsense::Apex6HapticBridge>(
            device_, hapticConfig, settings.routeRumble, settings.triggerStrengthPercent,
            settings.vibrationStrengthPercent, settings.pcmGainPercent,
            settings.gripDuckPercent, settings.triggerCeilingPercent,
            settings.routeRumble ? settings.pcmSampleRateHz : 1000U);
        apex6Bridge_->updateTriggerPositions(initial.l2, initial.r2);
    }
    if (settings.routeRumble && !apex6Pro()) {
        rumbleBridge_ = std::make_unique<dualsense::RumbleBridge>(
            device_, hapticConfig, settings.vibrationStrengthPercent);
    }
}

void FlydigiController::releaseFeedback() noexcept {
    adaptiveBridge_.reset();
    rumbleBridge_.reset();
    apex6Bridge_.reset();
    device_.stopAsyncWrites();
    std::string discardedWriteError;
    (void)device_.takeAsyncWriteError(discardedWriteError);
    asyncWriteError_.clear();
}

void FlydigiController::handleFeedback(const dualsense::DualSenseFeedback& feedback) {
    if (apex6Bridge_) apex6Bridge_->handle(feedback);
    if (adaptiveBridge_) adaptiveBridge_->handle(feedback);
    if (rumbleBridge_) rumbleBridge_->handle(feedback);
}

void FlydigiController::updateTriggerPositions(std::uint8_t left, std::uint8_t right) {
    if (apex6Bridge_) apex6Bridge_->updateTriggerPositions(left, right);
    if (adaptiveBridge_) adaptiveBridge_->updateTriggerPositions(left, right);
}

void FlydigiController::pollFeedback() {
    if (rumbleBridge_) rumbleBridge_->poll();
}

bool FlydigiController::startFeedback(std::string& error) {
    std::string cause;
    if (!device_.startAsyncWrites(cause)) {
        error = "Could not start the APEX feedback writer: " + cause;
        return false;
    }
    if (apex6Bridge_ && !apex6Bridge_->start(cause)) {
        error = "Could not start the Apex 6 haptic stream: " + cause;
        return false;
    }
    return true;
}

bool FlydigiController::resumeFeedbackWriter(std::string& error) {
    return device_.startAsyncWrites(error);
}

bool FlydigiController::feedbackFailed() {
    return (adaptiveBridge_ && adaptiveBridge_->failed()) ||
           (apex6Bridge_ && apex6Bridge_->failed()) ||
           (rumbleBridge_ && rumbleBridge_->failed()) ||
           device_.takeAsyncWriteError(asyncWriteError_);
}

std::optional<devices::ControllerFailure> FlydigiController::feedbackFailure() const {
    if (adaptiveBridge_ && adaptiveBridge_->failed()) {
        return devices::ControllerFailure{
            4, "Bridge stopped after an APEX write failure: " + adaptiveBridge_->error()};
    }
    if (apex6Bridge_ && apex6Bridge_->failed()) {
        return devices::ControllerFailure{
            4, "Bridge stopped after an Apex 6 haptic write failure: " + apex6Bridge_->error()};
    }
    if (rumbleBridge_ && rumbleBridge_->failed()) {
        return devices::ControllerFailure{
            12, "Bridge stopped after an APEX rumble write failure: " + rumbleBridge_->error()};
    }
    if (!asyncWriteError_.empty()) {
        return devices::ControllerFailure{
            4, "Bridge stopped after repeated APEX feedback write failures: " + asyncWriteError_};
    }
    return std::nullopt;
}

void FlydigiController::quiesceFeedback() noexcept {
    if (adaptiveBridge_) adaptiveBridge_->quiesce();
    device_.stopAsyncWrites(); // no queued effect may overtake the reset below
    apex6StopError_.clear();
    apex6StopOk_ = !apex6Bridge_ || apex6Bridge_->stop(apex6StopError_);
}

bool FlydigiController::resetRumble(std::string& error) {
    const bool ok = !rumbleBridge_ || device_.stopRumble(error);
    if (ok && rumbleResetOnExit_) rumbleResetOnExit_->dismiss();
    return ok;
}

bool FlydigiController::resetTriggers(bool controllerAbsent, std::string& error) {
    std::string resetError;
    const bool ok = apex6Pro() ? apex6StopOk_
                               : (controllerAbsent || device_.clearAll(resetError));
    if (apex6Pro() && !ok) resetError = apex6StopError_;
    if (ok && triggerResetOnExit_) triggerResetOnExit_->dismiss();
    if (!ok) {
        error = (apex6Pro() ? "Apex 6 haptic shutdown failed: "
                            : "LT/RT automatic reset failed: ") + resetError;
    }
    return ok;
}

std::string FlydigiController::feedbackRoutingSummary() const {
    std::string summary = apex6Pro()
        ? "Apex 6 trigger-vibration routing enabled.\n"
        : "Adaptive-trigger routing enabled.\n";
    summary += apex6Pro() && settings_.routeRumble
        ? "Apex 6 grip voice-coil and DualSense audio-haptics routing enabled.\n"
        : rumbleBridge_
            ? "Grip-rumble and DualSense audio-haptics routing enabled.\n"
            : "Grip-rumble and audio haptics routing remain disabled.\n";
    return summary;
}

std::string_view FlydigiController::routingName() const {
    return apex6Pro() ? "realtime-voice-coils" : "adaptive-triggers";
}

bool FlydigiController::rumbleRouted() const {
    return rumbleBridge_ || (apex6Bridge_ && settings_.routeRumble);
}

bool FlydigiController::usesHapticThreshold() const {
    return rumbleBridge_ != nullptr;
}

std::string_view FlydigiController::stoppedMessage() const {
    return apex6Pro() ? "Apex 6 trigger and grip voice coils stopped.\n"
                      : "LT and RT reset to Normal; grip rumble stopped.\n";
}

void FlydigiController::writeSummary(std::ostream& out,
                                     devices::SummarySection section) const {
    switch (section) {
    case devices::SummarySection::Triggers: {
        if (!apex6Pro()) {
            const auto bridgeStats = adaptiveBridge_
                ? adaptiveBridge_->stats()
                : dualsense::AdaptiveTriggerBridgeStats{};
            out << "translated_effects=" << bridgeStats.translated << '\n'
                << "active_effects=" << bridgeStats.active << '\n'
                << "normal_effects=" << bridgeStats.normal << '\n'
                << "deduplicated_effects=" << bridgeStats.deduplicated << '\n'
                << "neutral_requests=" << bridgeStats.neutral << '\n'
                << "unsupported_effects=" << bridgeStats.unsupported << '\n'
                << "write_failures=" << bridgeStats.writeFailures << '\n';
        }
        if (apex6Pro()) {
            const auto apex6Stats = apex6Bridge_
                ? apex6Bridge_->stats()
                : dualsense::Apex6HapticBridgeStats{};
            out << "apex6_hid_reports=" << apex6Stats.hidReports << '\n'
#ifdef ASB_RELEASE_LABEL
                << "asb_release=" ASB_RELEASE_LABEL "\n"
#endif
                << "apex6_trigger_left_updates=" << apex6Stats.triggerLeftUpdates << '\n'
                << "apex6_trigger_right_updates=" << apex6Stats.triggerRightUpdates << '\n'
                << "apex6_trigger_active_updates=" << apex6Stats.triggerActiveUpdates << '\n'
                << "apex6_trigger_stops=" << apex6Stats.triggerStops << '\n'
                << "apex6_trigger_unsupported=" << apex6Stats.triggerUnsupported << '\n'
                << "apex6_trigger_malformed=" << apex6Stats.triggerMalformed << '\n'
                << "apex6_trigger_rejected_stops=" << apex6Stats.triggerRejectedStops << '\n'
                << "apex6_trigger_deduplicated=" << apex6Stats.triggerDeduplicated << '\n'
                << "apex6_weapon_breaks=" << apex6Stats.weaponBreaks << '\n'
                << "apex6_bow_breaks=" << apex6Stats.bowBreaks << '\n'
                << "apex6_waveform_threshold_policy=native-pcm-preserved\n"
                << "apex6_pcm_gain_percent=" << apex6Stats.pcmGainPercent << '\n'
                << "apex6_sample_rate_hz=" << apex6Stats.sampleRateHz << '\n'
                << "apex6_waveform_2k_blocks=" << apex6Stats.waveform2kBlocks << '\n'
                << "apex6_waveform_upsampled_blocks=" << apex6Stats.waveformUpsampledBlocks << '\n'
                << "apex6_prime_reports=" << apex6Stats.primeReports << '\n'
                << "apex6_haptic_threshold_percent=0\n"
                << "apex6_pcm_output_left_peak=" << apex6Stats.pcmOutputLeftPeak << '\n'
                << "apex6_pcm_output_right_peak=" << apex6Stats.pcmOutputRightPeak << '\n'
                << "apex6_last_left_trigger_type="
                << static_cast<unsigned>(apex6Stats.lastLeftTriggerType) << '\n'
                << "apex6_last_right_trigger_type="
                << static_cast<unsigned>(apex6Stats.lastRightTriggerType) << '\n'
                << "apex6_trigger_left_frames=" << apex6Stats.leftTriggerFrames << '\n'
                << "apex6_trigger_right_frames=" << apex6Stats.rightTriggerFrames << '\n'
                << "apex6_trigger_both_frames=" << apex6Stats.bothTriggerFrames << '\n'
                << "apex6_trigger_retargets=" << apex6Stats.triggerRetargets << '\n'
                << "apex6_rumble_left_peak=" << apex6Stats.rumbleLeftPeak << '\n'
                << "apex6_rumble_right_peak=" << apex6Stats.rumbleRightPeak << '\n'
                << "apex6_rumble_updates=" << apex6Stats.rumbleUpdates << '\n'
                << "apex6_rumble_active_updates=" << apex6Stats.rumbleActiveUpdates << '\n'
                << "apex6_rumble_ignored_reports=" << apex6Stats.rumbleIgnoredReports << '\n'
                << "apex6_rumble_ignored_last_flags="
                << static_cast<unsigned>(apex6Stats.lastIgnoredRumbleEnableBits) << '\n'
                << "apex6_audio_envelope_reports=" << apex6Stats.audioEnvelopeReports << '\n'
                << "apex6_audio_envelope_active=" << apex6Stats.audioEnvelopeActive << '\n'
                << "apex6_waveform_left_active=" << apex6Stats.waveformLeftActiveBlocks << '\n'
                << "apex6_waveform_right_active=" << apex6Stats.waveformRightActiveBlocks << '\n'
                << "apex6_waveform_left_peak=" << apex6Stats.waveformLeftPeak << '\n'
                << "apex6_waveform_right_peak=" << apex6Stats.waveformRightPeak << '\n'
                << "apex6_waveform_silent_blocks=" << apex6Stats.waveformSilentBlocks << '\n'
                << "apex6_waveform_left_thresholded=" << apex6Stats.waveformLeftThresholded << '\n'
                << "apex6_waveform_right_thresholded=" << apex6Stats.waveformRightThresholded << '\n'
                << "apex6_waveform_active_drops=" << apex6Stats.waveformActiveDrops << '\n'
                << "apex6_waveform_left_active_rms=" << apex6Stats.waveformLeftActiveRms << '\n'
                << "apex6_waveform_right_active_rms=" << apex6Stats.waveformRightActiveRms << '\n'
                << "apex6_raw_audio_measured_blocks=" << apex6Stats.rawAudioMeasuredBlocks << '\n'
                << "apex6_raw_audio_frames=" << apex6Stats.rawAudioFrames << '\n'
                << "apex6_raw_speaker_left_peak=" << apex6Stats.rawAudioPeaks[0] << '\n'
                << "apex6_raw_speaker_right_peak=" << apex6Stats.rawAudioPeaks[1] << '\n'
                << "apex6_raw_haptic_left_peak=" << apex6Stats.rawAudioPeaks[2] << '\n'
                << "apex6_raw_haptic_right_peak=" << apex6Stats.rawAudioPeaks[3] << '\n'
                << "apex6_raw_haptic_left_rms=" << apex6Stats.rawHapticLeftRms << '\n'
                << "apex6_raw_haptic_right_rms=" << apex6Stats.rawHapticRightRms << '\n'
                << "apex6_waveform_active_rendered=" << apex6Stats.waveformActiveRendered << '\n'
                << "apex6_grip_envelope_frames=" << apex6Stats.gripEnvelopeFrames << '\n'
                << "apex6_grip_rumble_frames=" << apex6Stats.gripRumbleFrames << '\n'
                << "apex6_grip_rumble_masked_frames=" << apex6Stats.gripRumbleMaskedFrames << '\n'
                << "apex6_haptic_enables=" << apex6Stats.hapticEnables << '\n'
                << "apex6_haptic_disables=" << apex6Stats.hapticDisables << '\n'
                << "apex6_haptic_frames=" << apex6Stats.framesWritten << '\n'
                << "apex6_waveform_blocks=" << apex6Stats.waveformBlocks << '\n'
                << "apex6_waveform_rendered=" << apex6Stats.waveformBlocksRendered << '\n'
                << "apex6_waveform_dropped=" << apex6Stats.waveformBlocksDropped << '\n'
                << "apex6_waveform_queue_max_depth=" << apex6Stats.waveformQueueMaxDepth << '\n'
                << "apex6_waveform_sequence_gaps=" << apex6Stats.waveformSequenceGaps << '\n'
                << "apex6_waveform_duplicates=" << apex6Stats.waveformDuplicates << '\n'
                << "apex6_waveform_out_of_order=" << apex6Stats.waveformOutOfOrder << '\n'
                << "apex6_waveform_underruns=" << apex6Stats.waveformUnderruns << '\n'
                << "apex6_waveform_overflow_drops=" << apex6Stats.waveformOverflowDrops << '\n'
                << "apex6_waveform_stale_drops=" << apex6Stats.waveformStaleDrops << '\n'
                << "apex6_waveform_average_age_us="
                << (apex6Stats.waveformBlocksRendered == 0 ? 0
                    : apex6Stats.waveformTotalAgeUs / apex6Stats.waveformBlocksRendered) << '\n'
                << "apex6_waveform_maximum_age_us="
                << apex6Stats.waveformMaximumAgeUs << '\n'
                << "apex6_deadline_overruns=" << apex6Stats.deadlineOverruns << '\n'
                << "apex6_idle_frames_skipped=" << apex6Stats.idleFramesSkipped << '\n'
                << "apex6_idle_keepalives=" << apex6Stats.idleKeepalives << '\n'
                << "apex6_silent_waveform_skipped=" << apex6Stats.silentWaveformSkipped << '\n'
                << "apex6_write_failures=" << apex6Stats.writeFailures << '\n'
                << "apex6_average_write_us="
                << (apex6Stats.framesWritten == 0
                        ? 0 : apex6Stats.totalWriteDurationUs / apex6Stats.framesWritten)
                << '\n'
                << "apex6_maximum_write_us=" << apex6Stats.maximumWriteDurationUs << '\n';
            cli::writeApex6TriggerTrace(out, apex6Stats);
        }
        break;
    }
    case devices::SummarySection::Rumble: {
        if (apex6Pro()) break;
        const auto rumbleStats = rumbleBridge_
            ? rumbleBridge_->stats()
            : dualsense::RumbleBridgeStats{};
        out << "rumble_updates=" << rumbleStats.updates << '\n'
            << "rumble_writes=" << rumbleStats.writes << '\n'
            << "rumble_stops=" << rumbleStats.stops << '\n'
            << "rumble_deduplicated=" << rumbleStats.deduplicated << '\n'
            << "rumble_write_failures=" << rumbleStats.writeFailures << '\n'
            << "last_rumble_low=" << static_cast<unsigned>(rumbleStats.lastLowFrequency) << '\n'
            << "last_rumble_high=" << static_cast<unsigned>(rumbleStats.lastHighFrequency) << '\n'
            << "audio_haptics_processed=" << rumbleStats.audioFrames << '\n'
            << "audio_haptics_active=" << rumbleStats.audioActiveFrames << '\n'
            << "audio_haptics_active_percent=" << std::fixed << std::setprecision(2)
            << (rumbleStats.audioFrames == 0
                    ? 0.0
                    : 100.0 * static_cast<double>(rumbleStats.audioActiveFrames) /
                          static_cast<double>(rumbleStats.audioFrames))
            << std::defaultfloat << '\n'
            << "audio_haptics_rate_limited=" << rumbleStats.audioRateLimited << '\n'
            << "audio_haptics_timeouts=" << rumbleStats.audioTimeouts << '\n'
            << "audio_haptics_low_frames=" << rumbleStats.audioLowFrames << '\n'
            << "audio_haptics_medium_frames=" << rumbleStats.audioMediumFrames << '\n'
            << "audio_haptics_high_frames=" << rumbleStats.audioHighFrames << '\n'
            << "audio_haptics_threshold_percent=" << settings_.hapticThresholdPercent << '\n'
            << "audio_max_left_energy=" << rumbleStats.maximumLeftEnergy << '\n'
            << "audio_max_right_energy=" << rumbleStats.maximumRightEnergy << '\n'
            << "audio_max_left_peak=" << rumbleStats.maximumLeftPeak << '\n'
            << "audio_max_right_peak=" << rumbleStats.maximumRightPeak << '\n'
            << "audio_max_left_transient=" << rumbleStats.maximumLeftTransient << '\n'
            << "audio_max_right_transient=" << rumbleStats.maximumRightTransient << '\n'
            << "last_audio_low="
            << static_cast<unsigned>(rumbleStats.lastAudioLowFrequency) << '\n'
            << "last_audio_high="
            << static_cast<unsigned>(rumbleStats.lastAudioHighFrequency) << '\n';
        break;
    }
    case devices::SummarySection::Controller: {
        out << "apex_async_write_retries="
            << device_.asyncWriteRetries() << '\n';
        const auto asyncStats = device_.asyncWriteStats();
        out << "apex_async_write_attempts=" << asyncStats.writes << '\n'
            << "apex_async_coalesced_updates=" << asyncStats.coalesced << '\n'
            << "apex_async_slow_writes=" << asyncStats.slowWrites << '\n'
            << "apex_async_queue_max_us=" << asyncStats.maximumQueueUs << '\n'
            << "apex_async_write_max_us=" << asyncStats.maximumWriteUs << '\n'
            << "apex_connection=" << lastIdentity_->connectionName() << '\n'
            << "apex_connection_raw="
            << static_cast<unsigned>(lastIdentity_->connectionTypeRaw()) << '\n';
        if (!apex6Pro()) {
            out << "apex_feedback_writer="
                << (device_.asyncWritePolicy() ? "async" : "sync") << '\n';
        }
        if (apex4()) {
            const auto rumbleSpacing = configuredApex4RumbleSpacing();
            out << "apex4_rumble_spacing_ms=" << rumbleSpacing.spacing.count() << '\n'
                << "apex4_rumble_spacing_source="
                << (rumbleSpacing.overridden ? "ASB_APEX4_RUMBLE_MS" : "default") << '\n'
                << "apex4_trigger_spacing_ms="
                << kApex4TriggerWriteSpacing.count() << '\n';
        }
        if (apex5()) {
            const auto triggerWrites = device_.triggerWriteStats();
            const auto rumbleWrites = device_.rumbleWriteStats();
            out << "apex5_trigger_writes=" << triggerWrites.writes << '\n'
                << "apex5_trigger_writes_over_20ms=" << triggerWrites.slowWrites << '\n'
                << "apex5_trigger_write_max_us=" << triggerWrites.maximumWriteUs << '\n'
                << "apex5_rumble_writes=" << rumbleWrites.writes << '\n'
                << "apex5_rumble_writes_over_20ms=" << rumbleWrites.slowWrites << '\n'
                << "apex5_rumble_write_max_us=" << rumbleWrites.maximumWriteUs << '\n';
        }
        if (!apex6Pro()) {
            const auto bridgeStats = adaptiveBridge_
                ? adaptiveBridge_->stats()
                : dualsense::AdaptiveTriggerBridgeStats{};
            const auto printLast = [&out](std::string_view side, std::uint8_t dsType,
                                          const std::optional<ForceTriggerCommand>& command) {
                out << "last_" << side << "_ds_type=" << static_cast<unsigned>(dsType) << '\n';
                if (!command) {
                    out << "last_" << side << "_apex=none\n";
                    return;
                }
                out << "last_" << side << "_apex=" << static_cast<unsigned>(command->mode);
                for (const auto byte : command->params) out << ',' << static_cast<unsigned>(byte);
                out << '\n';
            };
            printLast("lt", bridgeStats.lastLeftDualSenseType, bridgeStats.lastLeftCommand);
            printLast("rt", bridgeStats.lastRightDualSenseType, bridgeStats.lastRightCommand);
            printLast("active_lt", bridgeStats.lastActiveLeftDualSenseType,
                      bridgeStats.lastActiveLeftCommand);
            printLast("active_rt", bridgeStats.lastActiveRightDualSenseType,
                      bridgeStats.lastActiveRightCommand);
            cli::writeAdaptiveTriggerDiagnostics(out, bridgeStats);
        }
        break;
    }
    }
}

devices::ControllerFamily controllerFamily() {
    devices::ControllerFamily family{};
    family.name = kFamilyName;
    family.findCandidates = [](std::string& error) {
        return diagnostics::orderApexCandidates(Apex5Device::findCandidates(error));
    };
    family.open = [](const HidDeviceInfo& info, const std::function<bool()>& shouldStop,
                     std::string& error, bool& identityUnanswered)
        -> std::unique_ptr<devices::PhysicalController> {
        identityUnanswered = false;
        auto device = Apex5Device::open(info, error);
        if (!device) return nullptr;
        if (!device->verifyIdentity(error, shouldStop)) {
            identityUnanswered = device->identityUnanswered();
            return nullptr;
        }
        return std::make_unique<FlydigiController>(std::move(*device));
    };
    return family;
}

FlydigiController* asFlydigi(devices::PhysicalController* controller) noexcept {
    return dynamic_cast<FlydigiController*>(controller);
}

} // namespace asb::flydigi
