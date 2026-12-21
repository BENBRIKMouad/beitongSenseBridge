#include "cli/Commands.h"
#include "cli/BridgeOptions.h"
#include "cli/BridgeRuntimeSupport.h"
#include "cli/BridgeTelemetry.h"
#include "cli/CommandSupport.h"
#include "core/ApexProfileRestoreGuard.h"
#include "diagnostics/HidDiagnostics.h"
#include "cli/PhysicalReattach.h"
#include "devices/ControllerRegistry.h"
#include "devices/PhysicalController.h"
#include "dualsense/DualSenseFirmware.h"
#include "dualsense/FeedbackRouter.h"
#include "dualsense/VirtualDualSense.h"
#include "dualsense/VirtualDualSenseStartup.h"
#include "dualsense/LightbarBridge.h"
#include "dualsense/TouchpadGestureProfile.h"
#include "flydigi/Apex5Protocol.h"
#include "flydigi/FlydigiController.h"
#include "platform/HidTransport.h"
#include "platform/AudioEndpointProtection.h"
#include "platform/CompetingHapticsEngines.h"
#include "platform/PhysicalControllerIsolation.h"
#include "platform/PhysicalInputFreshnessWatchdog.h"
#include "platform/PhysicalInputSource.h"
#include "platform/RunningProcesses.h"
#include "platform/SessionControl.h"
#include "platform/XInputGamepad.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace asb::cli {

int commandBridgeTriggers(int argc, char** argv) {
    const auto initializationStartedAt = std::chrono::steady_clock::now();
    g_stopRequested.store(false, std::memory_order_relaxed);
    BridgeCommandOptions options{};
    std::string error;
    if (!parseBridgeOptions(argc, argv, options, error)) {
        std::cerr << error << '\n' << bridgeCommandUsage() << '\n';
        return 1;
    }

    StartupPhaseTracker startup(std::cout, initializationStartedAt);
    StartupStallWatchdog startupWatchdog(startup, std::cerr, std::chrono::seconds(12));

    auto globalSessionStop = asb::platform::createGlobalSessionStop(error);
    if (!globalSessionStop) {
        std::cerr << "Bridge session ownership failed: " << error << '\n';
        return 13;
    }
    startup.enter("recovery");

    // A controller can go to sleep while a previous session is isolated. The
    // watchdog normally restores HidHide immediately, but run the idempotent
    // recovery here as well before enumerating a freshly-woken controller.
    // Pending profile/transport restoration may still need the controller to
    // finish waking; activate() retries that recovery once identity is back.
    asb::platform::ControllerRecoveryReport previousIsolation;
    std::string previousIsolationError;
    if (!asb::platform::TemporaryPhysicalControllerIsolation::recoverPending(
            previousIsolation, previousIsolationError)) {
        std::cerr << "Warning: pending controller recovery is incomplete: "
                  << previousIsolationError << '\n';
    }
    if (!previousIsolation.notice.empty()) {
        std::cout << previousIsolation.notice << '\n';
    }

    std::unique_ptr<asb::platform::SessionControl> sessionControl;
    if (options.sessionToken) {
        sessionControl = asb::platform::connectSessionControl(
            *options.sessionToken, options.sessionOwnerProcessId, error);
        if (!sessionControl) {
            std::cerr << "Bridge session IPC connection failed: " << error << '\n';
            return 13;
        }
        if (!sessionControl->publish(asb::platform::SessionPhase::Starting, 0,
                                     "Bridge initialization started.", error)) {
            std::string ignored;
            (void)sessionControl->signalReady(ignored);
            std::cerr << "Bridge session status initialization failed: " << error << '\n';
            return 13;
        }
    }
    const auto failSession = [&sessionControl](int exitCode, std::string_view message) {
        if (sessionControl) {
            std::string ignored;
            (void)sessionControl->publish(asb::platform::SessionPhase::Failed,
                                          exitCode, message, ignored);
            // Ready doubles as initialization-complete: on failure it wakes the
            // caller so it can read the status immediately instead of timing out.
            (void)sessionControl->signalReady(ignored);
        }
        return exitCode;
    };
    const auto startupCancellation = [&startup] {
        return "Bridge startup was cancelled by a stop request (phase: " + startup.phase() + ").";
    };
    const auto cancelStartup = [&] {
        const std::string message = startupCancellation();
        std::cout << message << '\n';
        return failSession(10, message);
    };
    startup.enter("identity");

    // Windows publishes the APEX container, mapped gamepad and vendor HID
    // collections independently after wake. Give the vendor interface a
    // bounded window to appear instead of failing on the first empty scan.
    std::unique_ptr<asb::devices::PhysicalController> controller;
    asb::devices::ControllerSelection candidateSelection{};
    const auto stopRequested = [&]() {
        return g_stopRequested.load(std::memory_order_relaxed) ||
               globalSessionStop->stopRequested() ||
               (sessionControl && sessionControl->stopRequested());
    };
    (void)asb::cli::retryDeviceOpen(
        asb::cli::DeviceOpenRetryPolicy{},
        [&](asb::cli::DeviceOpenFailure& failure) {
            error.clear();
            auto openFailure = asb::devices::ControllerOpenFailure::Other;
            const auto families = asb::devices::registeredControllerFamilies();
            controller = options.deviceIndex
                ? asb::devices::openControllerAt(families, options.deviceIndex,
                                                 stopRequested, error, openFailure)
                : asb::devices::openFirstVerifiedController(families, stopRequested, error,
                                                            openFailure, candidateSelection);
            failure = openFailure == asb::devices::ControllerOpenFailure::IdentityUnanswered
                ? asb::cli::DeviceOpenFailure::IdentityUnanswered
                : asb::cli::DeviceOpenFailure::Other;
            return controller != nullptr;
        },
        stopRequested);
    if (!controller) {
        if (stopRequested()) return cancelStartup();
        const std::string message = "APEX identity check failed: " + error;
        std::cerr << message << '\n';
        return failSession(3, message);
    }
    if (candidateSelection.candidates > 1)
        std::cout << asb::cli::describeCandidateSelection(candidateSelection, *controller) << std::endl;
    const auto controllerCaps = controller->caps();
    // APEX-only session steps (onboard profiles, Apex 5 input transport, RGB)
    // still drive the transport directly; every other step goes through the
    // device seam. device is null for other controller families.
    auto* const flydigiController = asb::flydigi::asFlydigi(controller.get());
    asb::flydigi::Apex5Device* const device =
        flydigiController ? &flydigiController->device() : nullptr;
    const bool apex6Pro = device && device->identity() && device->identity()->isApex6();
    if (options.apex6HapticGainExplicit && !controllerCaps.pcmHaptics) {
        constexpr std::string_view message =
            "--apex6-haptic-gain requires a verified Apex 6 Pro.";
        std::cerr << message << '\n';
        return failSession(2, message);
    }
    const auto competingEngines = asb::platform::findCompetingHapticsEngines(
        asb::platform::runningExecutableNames());
    if (!competingEngines.empty()) {
        std::cerr << asb::platform::competingHapticsEnginesWarning(competingEngines) << '\n';
    }
    if ((options.apex6GripDuckExplicit || options.apex6TriggerCeilingExplicit) &&
        !controllerCaps.pcmHaptics) {
        constexpr std::string_view message =
            "--apex6-grip-duck and --apex6-trigger-ceiling require a verified Apex 6 Pro.";
        std::cerr << message << '\n';
        return failSession(2, message);
    }
    if (sessionControl) sessionControl->markProgress(asb::platform::SessionProgress::ControllerVerified);
    startup.enter("calibration");
    const bool apex5 = device && device->identity() && device->identity()->isApex5();
    const std::string profileModelName = apex6Pro ? "Apex 6 Pro" : "Apex 5";
    const auto verifiedCalibrationModel = controller->calibrationModel();
    if (!applyControllerCalibration(options, verifiedCalibrationModel, error)) {
        std::cerr << error << '\n';
        return failSession(2, error);
    }
    const bool calibrationSupplied = options.controllerCalibrations[0] ||
                                     options.controllerCalibrations[1] ||
                                     options.controllerCalibrations[2];
    if (calibrationSupplied)
        std::cout << "Controller calibration selected after verification: " << verifiedCalibrationModel << '\n';
    if (options.apex6SampleRateExplicit && options.apex6SampleRateHz == 2000 &&
        !controllerCaps.pcmHaptics) {
        constexpr std::string_view message =
            "--apex6-rate requires a verified Apex 6 Pro.";
        std::cerr << message << '\n';
        return failSession(2, message);
    }
    if (options.apex6SampleRateHz == 2000 &&
        options.virtualBackend == asb::dualsense::VirtualDualSenseBackend::Sidecar) {
        if (options.apex6SampleRateExplicit && !calibrationSupplied) {
            constexpr std::string_view message =
                "--apex6-rate 2000 requires the integrated libVIIPER backend.";
            std::cerr << message << '\n';
            return failSession(2, message);
        }
        options.apex6SampleRateHz = 1000;
        options.apex6SampleRateExplicit = false;
    }
    asb::devices::InputTuning inputTuning{};
    inputTuning.gyroStrengthPercent = options.apex4GyroStrengthPercent;
    inputTuning.gyroYawStrengthPercent = options.apex4GyroYawStrengthPercent;
    controller->configureInput(inputTuning, std::cout, std::cerr);
    const auto tunePhysicalInput = [&](asb::dualsense::DualSenseInputState& state) {
        controller->tuneInput(state);
    };
    const auto applyBattery = [&](asb::platform::PhysicalInputSource& source) {
        if (const auto battery = controller->battery()) {
            source.setBatteryState(battery->percent, battery->chargeState);
        }
    };

    if (stopRequested()) return cancelStartup();
    startup.enter("controller-snapshot");
    std::string deferredApexNotice;
    if (!controller->recoverPendingState(deferredApexNotice, error)) {
        std::cerr << error << '\n';
        return failSession(11, error);
    }
    if (!deferredApexNotice.empty()) std::cout << deferredApexNotice << '\n';

    std::optional<asb::flydigi::ProfileStatus> originalProfile;
    std::optional<asb::flydigi::InputTransportStatus> originalInputTransport;
    bool profileSwitchRequired = false;
    bool profileSwitchAcknowledged = true;
    if (options.apexProfileSlot || (options.syncLightbar && !apex6Pro)) {
        const bool profileControlSupported =
            apex5 || (apex6Pro && device->identity()->supportsProfileSlots());
        if (!profileControlSupported) {
            const std::string message = apex6Pro
                ? "This Apex 6 Pro does not support onboard profile slots."
                : "APEX profile and RGB control require a verified Apex 5, or "
                  "a verified Apex 6 Pro for the profile slot alone.";
            std::cerr << message << '\n';
            return failSession(15, message);
        }

        asb::flydigi::ProfileStatus first{};
        asb::flydigi::ProfileStatus second{};
        if (!device->readProfileStatus(first, error)) {
            const std::string message =
                "Could not read the original " + profileModelName + " profile: " + error;
            std::cerr << message << '\n';
            return failSession(15, message);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        error.clear();
        if (!device->readProfileStatus(second, error) ||
            first.rawSlot != second.rawSlot) {
            const std::string message = error.empty()
                ? "The " + profileModelName + " profile changed during the startup preflight."
                : "Could not confirm the original " + profileModelName + " profile: " + error;
            std::cerr << message << '\n';
            return failSession(15, message);
        }
        if (first.switchBank) {
            const std::string message =
                "The " + profileModelName + " is using its Nintendo Switch profile bank; "
                "XInput profile and RGB control were refused.";
            std::cerr << message << '\n';
            return failSession(15, message);
        }
        originalProfile = first;
        profileSwitchRequired = options.apexProfileSlot &&
                                first.slot != *options.apexProfileSlot;
        if (profileSwitchRequired && apex5) {
            asb::flydigi::InputTransportStatus transport{};
            error.clear();
            if (!device->readInputTransportStatus(transport, error)) {
                const std::string message =
                    "Could not read the original Apex 5 input transport: " + error;
                std::cerr << message << '\n';
                return failSession(15, message);
            }
            originalInputTransport = transport;
        }
    }
    if (apex5 && !originalInputTransport) {
        asb::flydigi::InputTransportStatus transport{};
        error.clear();
        if (!device->readInputTransportStatus(transport, error)) {
            std::cerr << "Warning: could not read the original Apex 5 input "
                         "transport; raw motion routing will remain unchanged: "
                      << error << '\n';
            error.clear();
        } else {
            originalInputTransport = transport;
        }
    }
    if (originalInputTransport) {
        std::cout << "Apex 5 input transport snapshot: "
                  << asb::flydigi::describeInputTransport(*originalInputTransport)
                  << std::endl;
    }
    if (stopRequested()) return cancelStartup();
    startup.enter("trigger-baseline");
    // The controller arms its own exit guards for every step that succeeds.
    if (const auto baselineFailure = controller->establishFeedbackBaseline(options.routeRumble)) {
        const std::string message =
            (baselineFailure->step == asb::devices::BaselineStep::Triggers
                 ? "Could not establish a Normal trigger baseline: "
                 : "Could not establish a stopped grip-rumble baseline: ") +
            baselineFailure->error;
        std::cerr << message << '\n';
        return failSession(
            baselineFailure->step == asb::devices::BaselineStep::Triggers ? 4 : 12, message);
    }

    if (stopRequested()) return cancelStartup();
    startup.enter("physical-input");
    controller->beginInput(std::cerr);
    auto inputSource = controller->openInput(options.xinputIndex, error);
    if (!inputSource) {
        std::cerr << "Mandatory physical-input proxy creation failed: " << error << '\n';
        return failSession(8, "Mandatory physical-input proxy creation failed: " + error);
    }
    std::string inputBackend(inputSource->backendName());
    applyBattery(*inputSource);
    asb::dualsense::DualSenseInputState initialInput{};
    if (const auto battery = controller->battery()) {
        initialInput.batteryPercent = battery->percent;
        initialInput.chargeState = battery->chargeState;
    }
    const auto initialStatus = inputSource->waitForState(
        initialInput,
        inputSource->eventDriven() ? std::chrono::milliseconds(1000)
                                   : std::chrono::milliseconds(1),
        error);
    if (initialStatus != asb::platform::PhysicalInputStatus::State) {
        const std::string message = error.empty()
            ? "The selected APEX produced no complete input state during initialization."
            : error;
        std::cerr << "Mandatory physical-input proxy validation failed: " << message << '\n';
        return failSession(8, "Mandatory physical-input proxy validation failed: " + message);
    }
    tunePhysicalInput(initialInput);
    const auto physicalInputReadyAt = std::chrono::steady_clock::now();

    if (stopRequested()) return cancelStartup();
    startup.enter("feedback-routing");
    asb::dualsense::VirtualDualSenseBaseline dualSenseBaseline(snapshotDualSensePaths());
    const auto dualSenseProbeEnvironment = makeVirtualDualSenseProbeEnvironment(stopRequested);
    std::vector<asb::dualsense::VirtualDualSenseProbeReport> virtualProbeReports;
    asb::platform::VirtualDualSenseAudioEndpointProtection audioProtection;
    std::string audioProtectionError;
    if (!audioProtection.capture(audioProtectionError)) {
        std::cerr << "Warning: Windows default-audio protection is unavailable: "
                  << audioProtectionError << '\n';
    }

    asb::devices::FeedbackSettings feedbackSettings{};
    feedbackSettings.routeRumble = options.routeRumble;
    feedbackSettings.zoneEmulation = options.zoneEmulation;
    feedbackSettings.triggerStrengthPercent = options.triggerStrengthPercent;
    feedbackSettings.vibrationStrengthPercent = options.vibrationStrengthPercent;
    feedbackSettings.hapticThresholdPercent = options.hapticThresholdPercent;
    feedbackSettings.pcmGainPercent = options.apex6HapticGainPercent;
    feedbackSettings.gripDuckPercent = options.apex6GripDuckPercent;
    feedbackSettings.triggerCeilingPercent = options.apex6TriggerCeilingPercent;
    feedbackSettings.pcmSampleRateHz = options.apex6SampleRateHz;
    controller->createFeedback(feedbackSettings, initialInput);
    const auto lightbarSlot = options.apexProfileSlot.value_or(
        originalProfile ? originalProfile->slot : 0);
    auto lightbarBridge = options.syncLightbar && device
        ? std::make_unique<asb::dualsense::LightbarBridge>(
              *device, lightbarSlot,
              static_cast<std::uint8_t>((std::min)(options.lightbarBrightnessPercent, 100U)))
        : std::unique_ptr<asb::dualsense::LightbarBridge>{};
    if (lightbarBridge && lightbarBridge->failed()) {
        const std::string message =
            "Could not initialize temporary RGB routing: " + lightbarBridge->error();
        std::cerr << message << '\n';
        return failSession(16, message);
    }
    asb::dualsense::VirtualDualSenseOptions backendOptions{};
    backendOptions.viiperExecutable = std::move(options.viiperExecutable);
    backendOptions.backend = options.virtualBackend;
    backendOptions.captureAudioHapticsWaveform = controllerCaps.pcmHaptics;
    backendOptions.captureAudioHapticsWaveform2k =
        controllerCaps.pcmHaptics && options.routeRumble && options.apex6SampleRateHz == 2000;
    auto virtualDualSense = asb::dualsense::createVirtualDualSense(std::move(backendOptions));
    asb::dualsense::FeedbackRouter feedbackRouter;
    const auto makeFeedbackSink = [&]() -> asb::dualsense::FeedbackRouter::Sink {
        asb::dualsense::FeedbackRouter::Sink lightbarSink;
        if (auto* const lightbar = lightbarBridge.get()) {
            lightbarSink = [lightbar](const asb::dualsense::DualSenseFeedback& feedback) {
                lightbar->handle(feedback);
            };
        }
        return asb::devices::feedbackSinkFor(*controller, std::move(lightbarSink));
    };
    feedbackRouter.attach(makeFeedbackSink());
    asb::dualsense::VirtualDualSense::FeedbackHandler feedbackHandler =
        [&feedbackRouter](const asb::dualsense::DualSenseFeedback& feedback) {
            feedbackRouter.route(feedback);
        };
    std::future<bool> audioProtectionFuture;
    bool audioProtectionOk = true;
    const auto probeFirmware = [&dualSenseBaseline, &dualSenseProbeEnvironment,
                                &virtualProbeReports, &audioProtection,
                                &audioProtectionError, &audioProtectionFuture, &startup,
                                inspectHapticFormat = controllerCaps.pcmHaptics && options.routeRumble]
        (std::string& probeError) {
        startup.enter("firmware-check");
        if (audioProtectionFuture.valid()) {
            const bool previousProtectionOk = audioProtectionFuture.get();
            if (!previousProtectionOk) {
                std::cerr << "Warning: Windows default-audio protection failed: "
                          << audioProtectionError << '\n';
            }
        }
        audioProtectionError.clear();
        // Start watching as soon as each virtual controller has accepted its
        // initial state. This covers both the first attach and an automatic
        // recreation without delaying HID readiness verification.
        audioProtectionFuture = std::async(
            std::launch::async,
            [&audioProtection, &audioProtectionError, inspectHapticFormat]() {
                return !audioProtection.captured() ||
                       audioProtection.protectAfterVirtualDualSenseStart(
                           std::chrono::milliseconds(2000), audioProtectionError, inspectHapticFormat);
            });
        asb::dualsense::VirtualDualSenseProbeReport report{};
        report.attempt = virtualProbeReports.size() + 1;
        auto readiness = asb::dualsense::probeNewVirtualDualSense(
            dualSenseBaseline, asb::dualsense::VirtualDualSenseProbeTiming{},
            dualSenseProbeEnvironment, report, probeError);
        if (readiness) {
            std::cout << "virtual_startup_probe="
                      << asb::dualsense::describeVirtualDualSenseProbe(report) << '\n';
        } else {
            std::cerr << "Virtual DualSense readiness probe failed: "
                      << asb::dualsense::describeVirtualDualSenseProbe(report) << '\n';
        }
        virtualProbeReports.push_back(std::move(report));
        return readiness;
    };
    const auto waitForRemoval = [&dualSenseBaseline, &dualSenseProbeEnvironment,
                                 &startup](std::string& removalError) {
        startup.enter("virtual-dualsense");
        return asb::dualsense::waitForVirtualDualSenseRemoval(
            dualSenseBaseline, dualSenseProbeEnvironment, std::chrono::milliseconds(2000),
            std::chrono::milliseconds(150), removalError);
    };
    asb::dualsense::VirtualDualSenseStartupHooks startupHooks{};
    startupHooks.stopRequested = stopRequested;
    startupHooks.beforeAttempt = [&dualSenseBaseline](std::size_t) {
        dualSenseBaseline.reset(snapshotDualSensePaths());
    };

    if (stopRequested()) return cancelStartup();
    startup.enter("virtual-dualsense");
    asb::dualsense::VirtualDualSenseStartupResult startupResult{};
    if (!asb::dualsense::startVerifiedVirtualDualSense(
            *virtualDualSense, initialInput, feedbackHandler, probeFirmware,
            waitForRemoval, 2, startupResult, error, startupHooks)) {
        if (audioProtectionFuture.valid()) {
            (void)audioProtectionFuture.get();
        }
        if (startupResult.failure == asb::dualsense::VirtualDualSenseStartupFailure::Cancelled) {
            return cancelStartup();
        }
        std::cerr << error << '\n';
        const int exitCode =
            startupResult.failure ==
                    asb::dualsense::VirtualDualSenseStartupFailure::BackendOpen
                ? 6
                : startupResult.failure ==
                          asb::dualsense::VirtualDualSenseStartupFailure::InitialInput
                      ? 8
                      : 9;
        return failSession(exitCode, error);
    }
    const auto virtualInputReadyAt = startupResult.inputReadyAt;
    const auto firmwareCheckedAt = startupResult.verifiedAt;
    const auto virtualFirmware = startupResult.firmware;
    if (startupResult.attempts > 1) {
        std::cout << "Virtual DualSense readiness recovered after one automatic recreation.\n";
    }

    using MonitorPtr = std::unique_ptr<asb::platform::HidTransport,
                                       void (*)(asb::platform::HidTransport*)>;
    MonitorPtr virtualInputMonitor(nullptr, asb::platform::destroyHidTransport);
    if (options.verifyVirtualInput && startupResult.deviceInfo &&
        startupResult.deviceInfo->inputReportLength >= 64) {
        std::string openError;
        virtualInputMonitor.reset(
            asb::platform::createHidTransport(*startupResult.deviceInfo, openError));
        if (!virtualInputMonitor) error = std::move(openError);
    }
    if (options.verifyVirtualInput && !virtualInputMonitor) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline && !virtualInputMonitor) {
            std::string enumerateError;
            const auto devices = asb::platform::enumerateHidDevices(enumerateError);
            for (const auto& info : devices) {
                if (info.vendorId == 0x054C && info.productId == 0x0CE6 &&
                    info.usagePage == 0x0001 && info.usage == 0x0005 &&
                    info.inputReportLength >= 64 && !dualSenseBaseline.contains(info.path)) {
                    std::string openError;
                    virtualInputMonitor.reset(asb::platform::createHidTransport(info, openError));
                    if (!virtualInputMonitor) error = std::move(openError);
                    break;
                }
            }
            if (!virtualInputMonitor) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!virtualInputMonitor) {
            virtualDualSense->close();
            std::cerr << "Could not open the virtual DualSense HID input for verification: "
                      << (error.empty() ? "interface not found" : error) << '\n';
            return failSession(9, "Could not open the virtual DualSense HID input for verification: " +
                                      (error.empty() ? std::string("interface not found") : error));
        }
    }

    if (stopRequested()) {
        virtualDualSense->close();
        return cancelStartup();
    }
    startup.enter("isolation");
    asb::platform::TemporaryPhysicalControllerIsolation physicalIsolation;
    if (sessionControl) sessionControl->markProgress(asb::platform::SessionProgress::VirtualReady);
    if (!physicalIsolation.activate(
            controller->info(), options.sessionToken.value_or(""),
            profileSwitchRequired
                ? std::optional<std::uint8_t>(originalProfile->slot)
                : std::nullopt,
            error, stopRequested)) {
        virtualDualSense->close();
        if (stopRequested()) return cancelStartup();
        std::cerr << "Temporary APEX isolation failed: " << error << '\n';
        return failSession(11, "Temporary APEX isolation failed: " + error);
    }
    const auto isolationReadyAt = std::chrono::steady_clock::now();
    if (sessionControl) sessionControl->markProgress(asb::platform::SessionProgress::IsolationVerified);

    std::unique_ptr<asb::ApexProfileRestoreGuard> profileRestoreOnExit;
    const auto restoreTemporaryApexProfile =
        [&profileRestoreOnExit, &physicalIsolation](std::string& restoreError) {
            restoreError.clear();
            if (!profileRestoreOnExit) return true;
            if (!profileRestoreOnExit->restore(restoreError)) return false;
            if (!physicalIsolation.confirmApexProfileRestored(restoreError)) {
                return false;
            }
            return true;
        };
    const auto rollbackFailedProfileStartup =
        [&virtualDualSense, &profileRestoreOnExit, &physicalIsolation,
         &restoreTemporaryApexProfile, &failSession](int exitCode,
                                                     std::string message) {
            virtualDualSense->close();
            std::string profileRollbackError;
            bool profileRolledBack =
                restoreTemporaryApexProfile(profileRollbackError);
            std::string isolationRollbackError;
            const bool isolationRolledBack =
                physicalIsolation.restore(isolationRollbackError);
            if (isolationRolledBack && profileRestoreOnExit) {
                profileRolledBack = true;
                profileRestoreOnExit->dismiss();
            }
            if (!profileRolledBack) {
                message += "; original profile rollback failed: " +
                           profileRollbackError;
            }
            if (!isolationRolledBack) {
                message += "; controller session rollback failed: " +
                           isolationRollbackError;
            }
            std::cerr << message << '\n';
            return failSession(exitCode, message);
        };

    asb::platform::PhysicalInputSourceStats retiredInputStats{};
    bool inputTransportRecoveryArmed = false;
    unsigned int independentTriggerStartupRecoveries = 0;
    unsigned int independentTriggerRuntimeRecoveries = 0;
    asb::platform::IndependentTriggerLossPolicy independentTriggerLoss;
    const auto armInputTransportRecovery = [&]() {
        if (inputTransportRecoveryArmed) return true;
        if (!originalInputTransport) {
            error = "The original Apex 5 input transport is unknown; LT/RT recovery "
                    "was refused to preserve controller settings.";
            return false;
        }
        if (!physicalIsolation.armApexInputTransportRestore(
                originalInputTransport->controllerData,
                originalInputTransport->rawData, error)) return false;
        inputTransportRecoveryArmed = true;
        return true;
    };
    if (stopRequested()) return rollbackFailedProfileStartup(10, startupCancellation());
    startup.enter("controller-routing");
    const bool inputTransportRefreshRequired =
        apex5 && originalInputTransport &&
        (profileSwitchRequired || !originalInputTransport->controllerData ||
         !originalInputTransport->rawData);
    if (inputTransportRefreshRequired) {
        if (!armInputTransportRecovery()) {
            return rollbackFailedProfileStartup(
                11, "Could not arm Apex 5 input-transport recovery: " + error);
        }
        accumulatePhysicalInputStats(retiredInputStats, inputSource->stats());
        inputSource.reset();
    }

    if (profileSwitchRequired) {
        profileRestoreOnExit = std::make_unique<asb::ApexProfileRestoreGuard>(
            *device, originalProfile->slot);
        error.clear();
        profileSwitchAcknowledged =
            device->applyProfile(*options.apexProfileSlot, error);
        const std::string applyError = error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        asb::flydigi::ProfileStatus applied{};
        std::string statusError;
        const bool statusRead = device->readProfileStatus(applied, statusError);
        if (!statusRead || applied.switchBank ||
            applied.slot != *options.apexProfileSlot) {
            std::string message = "Could not verify the requested " + profileModelName + " profile";
            if (!profileSwitchAcknowledged && !applyError.empty()) {
                message += ": " + applyError;
            } else if (!statusRead && !statusError.empty()) {
                message += ": " + statusError;
            } else if (statusRead) {
                message += ": controller reported raw slot " +
                           std::to_string(applied.rawSlot);
            }
            return rollbackFailedProfileStartup(15, std::move(message));
        }

        // Selecting an onboard profile can reapply that slot's trigger mode.
        // Re-establish the bridge's neutral output baseline before declaring
        // the session ready, without modifying the saved onboard profile.
        if (const auto baselineFailure = controller->restoreFeedbackBaseline()) {
            if (baselineFailure->step == asb::devices::BaselineStep::Triggers) {
                return rollbackFailedProfileStartup(
                    4, "Could not establish a Normal trigger baseline after the "
                       "Apex 5 profile switch: " + baselineFailure->error);
            }
            return rollbackFailedProfileStartup(
                12, "Could not establish a stopped grip-rumble baseline after "
                    "the Apex 5 profile switch: " + baselineFailure->error);
        }

        // The firmware applies the new profile about one second after its ACK.
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    }

    if (inputTransportRefreshRequired) {
        std::string transportError;
        if (!device->setInputTransport(true, true, transportError)) {
            return rollbackFailedProfileStartup(
                8, "Could not restart the Apex 5 physical input stream after "
                   "transport refresh: " + transportError);
        }

        const auto reopenDeadline = std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(1500);
        std::string reopenError;
        do {
            reopenError.clear();
            inputSource = controller->openInput(options.xinputIndex, reopenError);
            if (!inputSource) {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        } while (!inputSource && std::chrono::steady_clock::now() < reopenDeadline);
        if (!inputSource) {
            return rollbackFailedProfileStartup(
                8, "Physical input source recreation failed after transport refresh: " +
                       reopenError);
        }
        inputBackend = std::string(inputSource->backendName());
        applyBattery(*inputSource);

        constexpr unsigned int kRequiredFreshReports = 3;
        unsigned int freshReports = 0;
        const auto validationDeadline = std::chrono::steady_clock::now() +
                                        std::chrono::milliseconds(1000);
        while (freshReports < kRequiredFreshReports &&
               std::chrono::steady_clock::now() < validationDeadline) {
            asb::dualsense::DualSenseInputState refreshedInput{};
            std::string validationError;
            const auto status = inputSource->waitForState(
                refreshedInput, std::chrono::milliseconds(100), validationError);
            if (status == asb::platform::PhysicalInputStatus::State) {
                tunePhysicalInput(refreshedInput);
                initialInput = refreshedInput;
                ++freshReports;
            } else if (status == asb::platform::PhysicalInputStatus::Disconnected ||
                       status == asb::platform::PhysicalInputStatus::Error) {
                return rollbackFailedProfileStartup(
                    8, "Physical input validation failed after transport refresh: " +
                           (validationError.empty()
                                ? std::string("the refreshed stream disconnected")
                                : validationError));
            }
        }
        if (freshReports < kRequiredFreshReports) {
            return rollbackFailedProfileStartup(
                8, "Physical input validation timed out after transport refresh; "
                   "the refreshed stream produced fewer than three reports.");
        }
        if (!virtualDualSense->updateInput(initialInput, error)) {
            return rollbackFailedProfileStartup(
                8, "Virtual DualSense resynchronization failed after transport refresh: " +
                       error);
        }
    }
    // Reuse the existing temporary-transport recovery and restore marker. An
    // ACK/readback saying rawData=true does not prove operator reports are live.
    // Reopen before changing routing so the new reader observes the restart.
    const auto restartIndependentTriggerStream =
        [&](asb::dualsense::DualSenseInputState& refreshed, std::string& restartError) {
            if (!armInputTransportRecovery()) {
                restartError = error;
                return false;
            }
            accumulatePhysicalInputStats(retiredInputStats, inputSource->stats());
            inputSource.reset();
            inputSource = controller->openInput(options.xinputIndex, restartError);
            if (!inputSource) return false;
            applyBattery(*inputSource);
            // Never disable controllerData or switch onboard profiles here.
            if (!device->setInputTransport(true, false, restartError) ||
                !device->setInputTransport(true, true, restartError)) return false;
            const auto status = inputSource->waitForState(
                refreshed, std::chrono::milliseconds(1000), restartError);
            if (status != asb::platform::PhysicalInputStatus::State) {
                if (restartError.empty()) restartError = "No mapped input state arrived after LT/RT stream restart.";
                return false;
            }
            // A generic XInput fallback must not masquerade as recovery of the
            // selected mapped/vendor source, especially under Full Screen Experience.
            if (!inputSource->requiresIndependentTriggers()) {
                restartError = "LT/RT recovery did not reacquire the Apex 5 combined-axis mapped/vendor source.";
                return false;
            }
            inputBackend = std::string(inputSource->backendName());
            return validateIndependentTriggerStream(
                *inputSource, refreshed, std::chrono::milliseconds(1000), restartError);
        };
    startup.enter("trigger-validation");
    if (apex5 && inputSource->requiresIndependentTriggers()) {
        std::string triggerValidationError;
        if (!validateIndependentTriggerStream(
                *inputSource, initialInput, std::chrono::milliseconds(1000),
                triggerValidationError)) {
            std::cerr << "Apex 5 independent LT/RT stream unavailable; attempting one "
                         "temporary routing restart: " << triggerValidationError << std::endl;
            ++independentTriggerStartupRecoveries;
            if (!restartIndependentTriggerStream(initialInput, triggerValidationError)) {
                return rollbackFailedProfileStartup(
                    8, "Apex 5 independent LT/RT validation failed after one restart: " +
                           triggerValidationError);
            }
        }
        if (!virtualDualSense->updateInput(initialInput, error)) {
            return rollbackFailedProfileStartup(
                8, "Virtual DualSense LT/RT resynchronization failed: " + error);
        }
        std::cout << "Apex 5 independent LT/RT stream verified." << std::endl;
    } else if (apex5 && inputSource->stats().vendorStates == 0) {
        std::cerr << "Warning: the Apex 5 vendor motion stream produced no state "
                     "during initialization. Standard controls remain active; "
                     "motion data will be merged if the stream resumes.\n";
    }

    startup.enter("feedback-start");
    if (!controller->startFeedback(error)) {
        virtualDualSense->close();
        return failSession(11, error);
    }

    if (controllerCaps.pcmHaptics && options.routeRumble && audioProtectionFuture.valid()) {
        // Prepared launch must see the audio preflight result before the game
        // opens this endpoint. APEX 4/5 retain their asynchronous startup path.
        audioProtectionOk = audioProtectionFuture.get();
        const auto format = audioProtection.hapticFormat();
        std::cout << "apex6_audio_format="
                  << asb::platform::hapticAudioFormatStatusName(format.status) << '\n'
                  << "apex6_audio_mix_channels=" << format.channels << '\n'
                  << "apex6_audio_channel_mask=" << format.channelMask << '\n'
                  << "apex6_audio_physical_speaker_mask=" << format.physicalSpeakerMask << std::endl;
        if (format.status != asb::platform::HapticAudioFormatStatus::Quadraphonic) {
            std::cerr << "Warning: virtual DualSense quadraphonic audio is not verified. "
                         "Native grip haptics may be silent. While the bridge is active, open "
                         "mmsys.cpl > Playback > Wireless Controller > Configure > Quadraphonic. "
                         "Keep your normal speakers as the default output, then restart the game "
                         "after configuration (or after recreating the bridge).\n";
        }
    }
    if (controllerCaps.pcmHaptics && options.routeRumble) {
        std::cout << "apex6_pcm_gain_percent=" << options.apex6HapticGainPercent << std::endl;
        std::cout << "apex6_sample_rate_hz=" << options.apex6SampleRateHz << std::endl;
        if (options.apex6SampleRateHz == 2000) {
            std::cerr << "Apex 6 2 kHz haptic stream enabled (default, --apex6-rate 1000 turns it off; "
                         "not validated over the long term): native grip PCM is sent "
                         "at 2000 samples per second when the integrated libVIIPER supports it; "
                         "otherwise it falls back to interpolated 1 kHz data. Light stutters are "
                         "possible during long continuous effects.\n";
        }
        std::cout << "apex6_haptic_threshold_percent=0" << std::endl;
        if (options.apex6HapticGainPercent > 100) {
            std::cerr << "Experimental Apex 6 native PCM gain enabled: quiet amplitudes are "
                         "increased with bounded compression, not a linear multiplier. "
                         "Trigger effects and native frequencies are not retuned.\n";
        }
        if (kApex6ShapingOptionsEnabled) {
            std::cout << "apex6_grip_duck_percent=" << options.apex6GripDuckPercent << std::endl;
        }
        if (options.apex6GripDuckPercent > 0) {
            std::cerr << "Experimental Apex 6 grip duck enabled: grip haptics are reduced by up to "
                      << options.apex6GripDuckPercent
                      << "% as a trigger travels from 8% to 39% of its range.\n";
        }
    }
    if (controllerCaps.pcmHaptics) {
        if (kApex6ShapingOptionsEnabled) {
            std::cout << "apex6_trigger_ceiling_percent=" << options.apex6TriggerCeilingPercent << std::endl;
        }
        if (options.apex6TriggerCeilingPercent < 100) {
            std::cerr << "Experimental Apex 6 trigger ceiling enabled: trigger vibration is softly "
                         "limited to "
                      << options.apex6TriggerCeilingPercent << "% of full scale.\n";
        }
    }
    if (sessionControl) {
        const bool readyPublished = sessionControl->publish(asb::platform::SessionPhase::Ready, 0,
                                     "ASB_READY|" + controller->describe(), error);
        if (readyPublished) sessionControl->markProgress(asb::platform::SessionProgress::RuntimeReady);
        if (!readyPublished ||
            !sessionControl->signalReady(error)) {
            virtualDualSense->close();
            const std::string signalError = error;
            std::string profileRollbackError;
            bool profileRolledBack =
                restoreTemporaryApexProfile(profileRollbackError);
            std::string isolationRollbackError;
            const bool isolationRolledBack =
                physicalIsolation.restore(isolationRollbackError);
            if (isolationRolledBack && profileRestoreOnExit) {
                profileRolledBack = true;
                profileRestoreOnExit->dismiss();
            }
            std::string message =
                "Bridge session ready signal failed: " + signalError;
            if (!profileRolledBack) {
                message += "; original profile rollback failed: " +
                           profileRollbackError;
            }
            if (!isolationRolledBack) {
                message += "; controller session rollback failed: " +
                           isolationRollbackError;
            }
            std::cerr << message << '\n';
            return failSession(13, message);
        }
    }
    startup.markReady();
    startupWatchdog.stop();

    const auto initializedAt = std::chrono::steady_clock::now();
    const auto initializationMilliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            initializedAt - initializationStartedAt).count();
    const auto physicalInputInitializationMilliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            physicalInputReadyAt - initializationStartedAt).count();
    const auto virtualInputInitializationMilliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            virtualInputReadyAt - physicalInputReadyAt).count();
    const auto firmwareInitializationMilliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            firmwareCheckedAt - virtualInputReadyAt).count();
    const auto isolationInitializationMilliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            isolationReadyAt - firmwareCheckedAt).count();
    const auto processUsageStarted = processUsageSnapshot();

    std::cout << "APEX verified: " << controller->describe()
              << ", connection: " << controller->connectionName() << '\n'
              << controller->feedbackRoutingSummary()
              << (lightbarBridge
                      ? "DualSense lightbar RGB synchronization enabled (brightness " +
                            std::to_string(lightbarBridge->brightness()) +
                            "%: Space Station " +
                            std::to_string(lightbarBridge->storedBrightness()) +
                            "%, limit " +
                            std::to_string(lightbarBridge->maxBrightness()) + "%).\n"
                      : std::string{})
              << "All APEX controls are proxied through " << inputBackend
              << " into the virtual DualSense.\n"
              << "Virtual DualSense backend: "
              << virtualDualSense->stats().backendVersion << ".\n"
              << (virtualFirmware
                      ? "Virtual DualSense firmware " +
                            hex16(virtualFirmware->updateVersion) +
                            (virtualFirmware->updateVersion >= 0x0630
                                 ? " verified.\n"
                                 : " is obsolete; newer games may disable native feedback.\n")
                      : "")
              << (virtualInputMonitor ? "Virtual DualSense HID input verification is enabled.\n" : "")
              << (options.touchpadProfile != asb::dualsense::TouchpadGestureProfile::None
                      ? "Touchpad gesture profile: " +
                            std::string(asb::dualsense::touchpadGestureProfileName(
                                options.touchpadProfile)) + ".\n"
                      : "")
              << (options.apexProfileSlot
                      ? "Apex onboard profile: " +
                            std::to_string(*options.apexProfileSlot + 1) +
                            (originalProfile && originalProfile->slot !=
                                                    *options.apexProfileSlot
                                 ? " (temporary; original profile " +
                                       std::to_string(originalProfile->slot + 1) +
                                       " will be restored).\n"
                                 : " (already active).\n")
                      : "")
              << (physicalIsolation.active()
                      ? "The original APEX game interface is hidden for this bridge session only.\n"
                      : "")
              << (sessionControl ? "Bridge session IPC is ready.\n" : "")
              << (controller->usesHapticThreshold()
                      ? "Audio-haptics activation threshold: " +
                            std::to_string(options.hapticThresholdPercent) + "%\n"
                      : "")
              << (options.duration ? "Bridge running...\n" : "Bridge running; press Ctrl+C to stop cleanly.\n");
    const auto started = initializedAt;
    bool disconnected = false;
    bool inputProxyFailed = false;
    std::string inputProxyError;
    std::optional<asb::dualsense::DualSenseInputState> lastPhysicalInput = initialInput;
    std::optional<asb::dualsense::DualSenseInputState> lastForwardedInput = initialInput;
    std::uint64_t inputSamples = 1;
    std::uint64_t buttonTransitions = 0;
    std::uint16_t seenButtons = 0;
    std::uint8_t seenDpad = 0;
    std::uint8_t maximumL2 = 0;
    std::uint8_t maximumR2 = 0;
    std::uint8_t maximumSimultaneousTriggers = 0;
    std::uint64_t simultaneousTriggerReports = 0;
    std::uint8_t minimumRightStickX = initialInput.rx;
    std::uint8_t maximumRightStickX = initialInput.rx;
    std::uint8_t minimumRightStickY = initialInput.ry;
    std::uint8_t maximumRightStickY = initialInput.ry;
    std::uint64_t virtualInputReports = 0;
    std::uint8_t virtualSeenFace = 0;
    std::uint8_t virtualSeenShoulders = 0;
    std::uint8_t virtualSeenSystem = 0;
    std::uint16_t virtualSeenDpadHats = 0;
    std::uint8_t virtualMaximumL2 = 0;
    std::uint8_t virtualMaximumR2 = 0;
    std::uint8_t virtualMaximumSimultaneousTriggers = 0;
    std::uint64_t virtualSimultaneousTriggerReports = 0;
    std::uint8_t virtualMinimumRightStickX = 0xFF;
    std::uint8_t virtualMaximumRightStickX = 0;
    std::uint8_t virtualMinimumRightStickY = 0xFF;
    std::uint8_t virtualMaximumRightStickY = 0;
    std::uint64_t virtualTouchStarts = 0;
    std::uint64_t virtualTouchActiveReports = 0;
    std::uint64_t virtualTouchMovementReports = 0;
    std::uint64_t coalescedInputReports = 0;
    std::uint64_t keepaliveInputReports = 0;
    std::uint64_t forwardedPhysicalReports = 1;
    MicrosecondLatencyHistogram forwardingLatency;
    std::uint16_t virtualTouchMinimumX = 0xFFFF;
    std::uint16_t virtualTouchMaximumX = 0;
    std::uint16_t virtualTouchMinimumY = 0xFFFF;
    std::uint16_t virtualTouchMaximumY = 0;
    bool virtualTouchWasActive = false;
    std::uint16_t previousVirtualTouchX = 0;
    std::uint16_t previousVirtualTouchY = 0;
    std::vector<std::uint8_t> virtualInputBuffer(64, 0);
    ButtonHoldTracker mappedTouchpadHold;
    ButtonHoldTracker virtualTouchpadHold;
    asb::dualsense::TouchpadGestureMapper touchpadGestureMapper(
        options.touchpadProfile);
    auto lastInputForwardedAt = std::chrono::steady_clock::now();
    constexpr auto kInputKeepalive = std::chrono::milliseconds(100);
    controller->beginRuntime(std::chrono::steady_clock::now());
    asb::platform::PhysicalInputFreshnessWatchdog inputFreshness(
        std::chrono::seconds(1), started);

    enum class LossOutcome { Resumed, Stopped, GaveUp };
    const bool reattachSupported =
        controllerCaps.reattach && options.reattachWindow.count() > 0;
    const bool singleControllerSession = candidateSelection.candidates <= 1;
    asb::cli::PhysicalReattachBudget reattachBudget;
    unsigned int physicalReattaches = 0;
    std::chrono::milliseconds physicalLostTotal{0};
    bool physicalAbsent = false;

    const auto attachReturningController = [&](const asb::HidDeviceInfo& lostInterface,
                                               std::string& attachError) -> bool {
        return controller->reacquire(lostInterface, singleControllerSession, stopRequested,
                                     attachError);
    };

    unsigned int isolationRefreshFailures = 0;
    constexpr unsigned int kMaximumIsolationRefreshFailures = 6;
    const auto bringUpReturnedController =
        [&](asb::dualsense::DualSenseInputState& fresh, std::string& bringUpError,
            bool& fatal) -> bool {
        fatal = false;
        std::string isolationError;
        if (!physicalIsolation.refreshTargets(controller->info(), isolationError)) {
            bringUpError = "controller isolation could not be refreshed: " + isolationError;
            fatal = ++isolationRefreshFailures >= kMaximumIsolationRefreshFailures;
            return false;
        }
        isolationRefreshFailures = 0;
        if (apex5) {
            std::optional<asb::flydigi::ProfileStatus> profile;
            std::optional<asb::flydigi::InputTransportStatus> transport;
            std::string statusError;
            if (options.apexProfileSlot) {
                asb::flydigi::ProfileStatus status{};
                if (device->readProfileStatus(status, statusError)) profile = status;
            }
            asb::flydigi::InputTransportStatus transportStatus{};
            if (device->readInputTransportStatus(transportStatus, statusError)) {
                transport = transportStatus;
            }
            const auto steps = asb::cli::planPhysicalReattach(
                options.apexProfileSlot, profile, transport);
            if (steps.applyProfile) {
                if (!device->applyProfile(*options.apexProfileSlot, bringUpError)) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                asb::flydigi::ProfileStatus applied{};
                if (!device->readProfileStatus(applied, bringUpError) || applied.switchBank ||
                    applied.slot != *options.apexProfileSlot) {
                    if (bringUpError.empty()) bringUpError = "the requested profile was not retained";
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1100));
            }
            if (steps.setInputTransport) {
                error.clear();
                if (!armInputTransportRecovery()) {
                    bringUpError = error;
                    fatal = true;
                    return false;
                }
                if (!device->setInputTransport(true, true, bringUpError)) return false;
            }
        }
        if (auto baselineFailure = controller->restoreFeedbackBaseline()) {
            bringUpError = std::move(baselineFailure->error);
            return false;
        }

        std::unique_ptr<asb::platform::PhysicalInputSource> reopened;
        const auto reopenDeadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        do {
            bringUpError.clear();
            reopened = controller->openInput(options.xinputIndex, bringUpError);
            if (!reopened) std::this_thread::sleep_for(std::chrono::milliseconds(25));
        } while (!reopened && std::chrono::steady_clock::now() < reopenDeadline &&
                 !stopRequested());
        if (!reopened) return false;
        applyBattery(*reopened);
        constexpr unsigned int kRequiredFreshReports = 3;
        unsigned int freshReports = 0;
        const auto validationDeadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (freshReports < kRequiredFreshReports &&
               std::chrono::steady_clock::now() < validationDeadline && !stopRequested()) {
            asb::dualsense::DualSenseInputState sample{};
            std::string sampleError;
            const auto status = reopened->waitForState(
                sample, std::chrono::milliseconds(100), sampleError);
            if (status == asb::platform::PhysicalInputStatus::State) {
                tunePhysicalInput(sample);
                fresh = sample;
                ++freshReports;
            } else if (status == asb::platform::PhysicalInputStatus::Disconnected ||
                       status == asb::platform::PhysicalInputStatus::Error) {
                bringUpError = sampleError.empty() ? "the input stream disconnected" : sampleError;
                return false;
            }
        }
        if (freshReports < kRequiredFreshReports) {
            bringUpError = "the input stream produced fewer than three reports";
            return false;
        }
        inputSource = std::move(reopened);
        if (apex5 && inputSource->requiresIndependentTriggers()) {
            std::string triggerError;
            if (!validateIndependentTriggerStream(
                    *inputSource, fresh, std::chrono::milliseconds(1000), triggerError) &&
                !restartIndependentTriggerStream(fresh, triggerError)) {
                bringUpError = triggerError;
                return false;
            }
        }
        inputBackend = std::string(inputSource->backendName());
        if (!controller->resumeFeedbackWriter(bringUpError)) return false;
        return true;
    };

    const auto resumeAfterPhysicalLoss =
        [&](asb::cli::PhysicalLossCause cause, std::string& failureMessage) -> LossOutcome {
        const auto lostAt = std::chrono::steady_clock::now();
        if (!reattachBudget.allows(lostAt)) {
            failureMessage = "The physical controller was lost too many times within 10 minutes; "
                             "automatic reattachment stopped.";
            return LossOutcome::GaveUp;
        }
        reattachBudget.record(lostAt);
        std::cout << "Physical controller lost ("
                  << asb::cli::describePhysicalLossCause(cause)
                  << "); the virtual DualSense stays connected. Waiting up to "
                  << options.reattachWindow.count() << " s for the controller." << std::endl;
        if (sessionControl) sessionControl->markProgress(asb::platform::SessionProgress::PhysicalLost);

        asb::dualsense::DualSenseInputState neutral{};
        if (lastPhysicalInput) {
            neutral.batteryPercent = lastPhysicalInput->batteryPercent;
            neutral.chargeState = lastPhysicalInput->chargeState;
        }
        std::string neutralError;
        (void)virtualDualSense->updateInput(neutral, neutralError);
        lastForwardedInput = neutral;

        const asb::HidDeviceInfo lostInterface = controller->info();
        feedbackRouter.detach();
        if (lightbarBridge) lightbarBridge->suspend();
        controller->releaseFeedback();
        if (inputSource) {
            accumulatePhysicalInputStats(retiredInputStats, inputSource->stats());
            inputSource.reset();
        }
        controller->releaseTransport();
        physicalAbsent = true;

        const auto deadline = lostAt + options.reattachWindow;
        auto nextKeepalive = lostAt;
        auto nextScan = lostAt;
        std::string lastReported;
        for (;;) {
            if (stopRequested()) return LossOutcome::Stopped;
            const auto now = std::chrono::steady_clock::now();
            if (options.duration && now - started >= *options.duration) return LossOutcome::Stopped;
            if (now >= deadline) {
                failureMessage = "The physical controller did not return within " +
                                 std::to_string(options.reattachWindow.count()) + " seconds.";
                return LossOutcome::GaveUp;
            }
            if (!virtualDualSense->connected()) {
                disconnected = true;
                if (sessionControl) sessionControl->markInterrupted(
                    asb::platform::SessionInterruption::VirtualDisconnected);
                failureMessage = "The virtual DualSense disconnected while waiting for the physical controller.";
                return LossOutcome::GaveUp;
            }
            if (now >= nextKeepalive) {
                nextKeepalive = now + asb::cli::kReattachNeutralKeepalive;
                (void)virtualDualSense->updateInput(neutral, neutralError);
            }
            if (now >= nextScan) {
                std::string attachError;
                bool attached = attachReturningController(lostInterface, attachError);
                std::string bringUpError;
                bool fatal = false;
                asb::dualsense::DualSenseInputState fresh{};
                if (attached) {
                    attached = bringUpReturnedController(fresh, bringUpError, fatal);
                    if (!attached) {
                        if (inputSource) {
                            accumulatePhysicalInputStats(retiredInputStats, inputSource->stats());
                            inputSource.reset();
                        }
                        controller->releaseTransport();
                    }
                }
                if (fatal) {
                    failureMessage = "Could not reattach the physical controller: " + bringUpError;
                    return LossOutcome::GaveUp;
                }
                if (attached) {
                    controller->createFeedback(feedbackSettings, fresh);
                    if (lightbarBridge) (void)lightbarBridge->resume();
                    feedbackRouter.attach(makeFeedbackSink());
                    if (!virtualDualSense->updateInput(fresh, neutralError)) {
                        if (sessionControl) sessionControl->markInterrupted(
                            asb::platform::SessionInterruption::VirtualDisconnected);
                        failureMessage = "Virtual DualSense resynchronization failed: " + neutralError;
                        return LossOutcome::GaveUp;
                    }
                    const auto resumedAt = std::chrono::steady_clock::now();
                    lastPhysicalInput = fresh;
                    lastForwardedInput = fresh;
                    lastInputForwardedAt = resumedAt;
                    controller->beginRuntime(resumedAt);
                    inputFreshness.observeFreshState(resumedAt);
                    independentTriggerLoss.streamReady();
                    controller->confirmReattached();
                    physicalAbsent = false;
                    ++physicalReattaches;
                    const auto lostFor = std::chrono::duration_cast<std::chrono::milliseconds>(
                        resumedAt - lostAt);
                    physicalLostTotal += lostFor;
                    if (sessionControl) sessionControl->clearProgress(
                        asb::platform::SessionProgress::PhysicalLost);
                    std::cout << "Physical controller reattached after " << lostFor.count()
                              << " ms: " << controller->describe()
                              << ", connection: " << controller->connectionName()
                              << "; the game keeps its virtual DualSense." << std::endl;
                    return LossOutcome::Resumed;
                }
                const std::string reason = !attachError.empty() ? attachError : bringUpError;
                if (!reason.empty() && reason != lastReported) {
                    lastReported = reason;
                    std::cout << "Waiting for the physical controller: " << reason << std::endl;
                }
                nextScan = std::chrono::steady_clock::now() + asb::cli::kReattachPollInterval;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    };

    const auto handleLoss = [&](asb::cli::PhysicalLossCause cause,
                                asb::platform::SessionInterruption interruption,
                                std::string_view legacyMessage) -> LossOutcome {
        std::string failureMessage;
        const auto outcome = reattachSupported
            ? resumeAfterPhysicalLoss(cause, failureMessage)
            : LossOutcome::GaveUp;
        if (outcome != LossOutcome::GaveUp) return outcome;
        inputProxyFailed = true;
        if (sessionControl) sessionControl->markInterrupted(
            physicalAbsent ? asb::platform::SessionInterruption::PhysicalDisconnected
                           : interruption);
        if (!failureMessage.empty()) {
            inputProxyError = failureMessage;
        } else if (inputProxyError.empty()) {
            inputProxyError = std::string(legacyMessage);
        }
        return outcome;
    };

    const auto feedbackFailureSeen = [&]() { return controller->feedbackFailed(); };

    while (!g_stopRequested.load(std::memory_order_relaxed) &&
           !globalSessionStop->stopRequested() &&
           (!sessionControl || !sessionControl->stopRequested())) {
        if (feedbackFailureSeen()) {
            if (reattachSupported &&
                handleLoss(asb::cli::PhysicalLossCause::FeedbackFailed,
                           asb::platform::SessionInterruption::FeedbackLost,
                           "Bridge stopped after an APEX feedback write failure.") ==
                    LossOutcome::Resumed) {
                continue;
            }
            break;
        }
        controller->tick(std::chrono::steady_clock::now(), *inputSource, std::cerr);
        controller->pollFeedback();
        asb::dualsense::DualSenseInputState input{};
        const auto inputWait = inputSource->eventDriven()
            ? std::chrono::milliseconds(8)
            : std::chrono::milliseconds(1);
        auto inputStatus = inputSource->waitForState(
            input, inputWait, inputProxyError);
        const bool independentTriggersStale =
            (inputStatus == asb::platform::PhysicalInputStatus::State ||
             inputStatus == asb::platform::PhysicalInputStatus::Timeout) &&
            inputSource->requiresIndependentTriggers() &&
            !inputSource->independentTriggersReady();
        if (!independentTriggersStale) {
            independentTriggerLoss.streamReady();
        }
        // Stale states still forward mapped input; independent bytes are withheld.
        const auto independentTriggerAction = independentTriggersStale
            ? independentTriggerLoss.streamStale()
            : asb::platform::IndependentTriggerLossPolicy::Action::Continue;
        if (independentTriggerAction != asb::platform::IndependentTriggerLossPolicy::Action::Continue) {
            // Mapped traffic cannot keep a missing independent stream "healthy".
            // Stop forwarding before any canceled or stale trigger state leaks.
            bool recovered = false;
            if (independentTriggerAction == asb::platform::IndependentTriggerLossPolicy::Action::Recover) {
                ++independentTriggerRuntimeRecoveries;
                independentTriggerLoss.recoveryAttempted();
                std::cerr << "Apex 5 independent LT/RT stream lost; attempting a "
                             "temporary routing restart (" << independentTriggerLoss.recentRecoveries()
                          << "/" << asb::platform::IndependentTriggerLossPolicy::kMaximumRecoveriesPerWindow
                          << " in 10 min)." << std::endl;
                asb::dualsense::DualSenseInputState neutral{};
                neutral.batteryPercent = input.batteryPercent;
                neutral.chargeState = input.chargeState;
                if (virtualDualSense->updateInput(neutral, inputProxyError)) {
                    lastForwardedInput = neutral;
                    recovered = restartIndependentTriggerStream(input, inputProxyError);
                }
            } else {
                inputProxyError = "The independent Apex 5 LT/RT stream stayed unavailable after " +
                    std::to_string(asb::platform::IndependentTriggerLossPolicy::kMaximumRecoveriesPerWindow) +
                    " recoveries within 10 minutes.";
            }
            if (!recovered) {
                inputProxyFailed = true;
                if (sessionControl) sessionControl->markInterrupted(
                    asb::platform::SessionInterruption::InputStreamLost);
                if (inputProxyError.empty()) inputProxyError = "Independent Apex 5 LT/RT recovery failed.";
                break;
            }
            inputStatus = asb::platform::PhysicalInputStatus::State;
            std::cout << "Apex 5 independent LT/RT stream recovered." << std::endl;
        }
        bool forwardInput = false;
        const auto inputObservedAt = std::chrono::steady_clock::now();
        if (inputStatus == asb::platform::PhysicalInputStatus::State) {
            tunePhysicalInput(input);
            controller->observeInput(input, inputObservedAt, std::cerr);
            inputFreshness.observeFreshState(inputObservedAt);
            controller->updateTriggerPositions(input.l2, input.r2);
            ++inputSamples;
            seenButtons = static_cast<std::uint16_t>(seenButtons | input.buttons);
            seenDpad = static_cast<std::uint8_t>(seenDpad | input.dpad);
            if (input.l2 > maximumL2) maximumL2 = input.l2;
            if (input.r2 > maximumR2) maximumR2 = input.r2;
            maximumSimultaneousTriggers = (std::max)(
                maximumSimultaneousTriggers, (std::min)(input.l2, input.r2));
            if (input.l2 > 30 && input.r2 > 30) {
                ++simultaneousTriggerReports;
            }
            minimumRightStickX = (std::min)(minimumRightStickX, input.rx);
            maximumRightStickX = (std::max)(maximumRightStickX, input.rx);
            minimumRightStickY = (std::min)(minimumRightStickY, input.ry);
            maximumRightStickY = (std::max)(maximumRightStickY, input.ry);
            if (lastPhysicalInput && lastPhysicalInput->buttons != input.buttons) {
                ++buttonTransitions;
            }
            lastPhysicalInput = input;
            mappedTouchpadHold.observe(
                (input.buttons & asb::dualsense::button::kTouchpadClick) != 0,
                inputObservedAt);
            if (options.touchpadProfile != asb::dualsense::TouchpadGestureProfile::None) {
                touchpadGestureMapper.transform(input, inputObservedAt);
            }
            // Changed states go out immediately; unchanged ones only as a keepalive.
            forwardInput = !lastForwardedInput || *lastForwardedInput != input ||
                           (inputSource->eventDriven() &&
                            inputObservedAt - lastInputForwardedAt >= kInputKeepalive);
            if (!forwardInput) ++coalescedInputReports;
        } else if (inputStatus == asb::platform::PhysicalInputStatus::Timeout) {
            if (inputSource->eventDriven() && inputFreshness.expired(inputObservedAt)) {
                inputProxyError =
                    "The mandatory physical controller input stream produced no fresh "
                    "report for one second.";
                const auto outcome = handleLoss(
                    asb::cli::PhysicalLossCause::InputStale,
                    asb::platform::SessionInterruption::InputStreamLost, inputProxyError);
                if (outcome == LossOutcome::Resumed) {
                    inputProxyError.clear();
                    continue;
                }
                break;
            }
            if (lastPhysicalInput) {
                input = *lastPhysicalInput;
                if (options.touchpadProfile != asb::dualsense::TouchpadGestureProfile::None) {
                    touchpadGestureMapper.transform(input, inputObservedAt);
                }
                forwardInput = !lastForwardedInput ||
                               *lastForwardedInput != input ||
                               inputObservedAt - lastInputForwardedAt >= kInputKeepalive;
            }
        } else {
            const bool sourceDisconnected =
                inputStatus == asb::platform::PhysicalInputStatus::Disconnected;
            if (inputProxyError.empty()) {
                inputProxyError = sourceDisconnected
                    ? "The mandatory physical controller input source disconnected."
                    : "The mandatory physical controller input source failed.";
            }
            const auto outcome = handleLoss(
                sourceDisconnected ? asb::cli::PhysicalLossCause::InputDisconnected
                                   : asb::cli::PhysicalLossCause::InputFailed,
                sourceDisconnected ? asb::platform::SessionInterruption::PhysicalDisconnected
                                   : asb::platform::SessionInterruption::InputStreamLost,
                inputProxyError);
            if (outcome == LossOutcome::Resumed) {
                inputProxyError.clear();
                continue;
            }
            break;
        }
        if (forwardInput) {
            if (!virtualDualSense->updateInput(input, inputProxyError)) {
                inputProxyFailed = true;
                if (sessionControl) sessionControl->markInterrupted(
                    asb::platform::SessionInterruption::VirtualDisconnected);
                break;
            }
            forwardingLatency.observe(std::chrono::steady_clock::now() - inputObservedAt);
            if (inputStatus == asb::platform::PhysicalInputStatus::State &&
                (!lastForwardedInput || *lastForwardedInput != input)) {
                ++forwardedPhysicalReports;
            } else {
                ++keepaliveInputReports;
            }
            lastForwardedInput = input;
            lastInputForwardedAt = inputObservedAt;
        }
        if (virtualInputMonitor) {
            std::size_t bytesRead = 0;
            std::string readError;
            const auto readStatus = virtualInputMonitor->readInputReport(
                virtualInputBuffer, std::chrono::milliseconds(1), bytesRead, readError);
            if (readStatus == asb::platform::HidReadStatus::Error) {
                inputProxyFailed = true;
                inputProxyError = "Virtual DualSense HID verification failed: " + readError;
                break;
            }
            if (readStatus == asb::platform::HidReadStatus::Data &&
                bytesRead >= 11 && virtualInputBuffer[0] == 0x01) {
                ++virtualInputReports;
                const auto hat = static_cast<std::uint8_t>(virtualInputBuffer[8] & 0x0F);
                if (hat < 16) {
                    virtualSeenDpadHats = static_cast<std::uint16_t>(
                        virtualSeenDpadHats | (std::uint16_t{1} << hat));
                }
                virtualSeenFace = static_cast<std::uint8_t>(
                    virtualSeenFace | (virtualInputBuffer[8] & 0xF0));
                virtualSeenShoulders = static_cast<std::uint8_t>(
                    virtualSeenShoulders | virtualInputBuffer[9]);
                virtualSeenSystem = static_cast<std::uint8_t>(
                    virtualSeenSystem | virtualInputBuffer[10]);
                virtualTouchpadHold.observe(
                    (virtualInputBuffer[10] & 0x02) != 0,
                    std::chrono::steady_clock::now());
                if (bytesRead >= 37) {
                    const bool touchActive = (virtualInputBuffer[33] & 0x80) == 0;
                    if (touchActive) {
                        const auto touchX = static_cast<std::uint16_t>(
                            virtualInputBuffer[34] |
                            ((virtualInputBuffer[35] & 0x0F) << 8));
                        const auto touchY = static_cast<std::uint16_t>(
                            (virtualInputBuffer[35] >> 4) |
                            (virtualInputBuffer[36] << 4));
                        ++virtualTouchActiveReports;
                        if (!virtualTouchWasActive) ++virtualTouchStarts;
                        if (virtualTouchWasActive &&
                            (touchX != previousVirtualTouchX ||
                             touchY != previousVirtualTouchY)) {
                            ++virtualTouchMovementReports;
                        }
                        virtualTouchMinimumX = (std::min)(virtualTouchMinimumX, touchX);
                        virtualTouchMaximumX = (std::max)(virtualTouchMaximumX, touchX);
                        virtualTouchMinimumY = (std::min)(virtualTouchMinimumY, touchY);
                        virtualTouchMaximumY = (std::max)(virtualTouchMaximumY, touchY);
                        previousVirtualTouchX = touchX;
                        previousVirtualTouchY = touchY;
                    }
                    virtualTouchWasActive = touchActive;
                }
                if (virtualInputBuffer[5] > virtualMaximumL2) virtualMaximumL2 = virtualInputBuffer[5];
                if (virtualInputBuffer[6] > virtualMaximumR2) virtualMaximumR2 = virtualInputBuffer[6];
                virtualMaximumSimultaneousTriggers = (std::max)(
                    virtualMaximumSimultaneousTriggers,
                    (std::min)(virtualInputBuffer[5], virtualInputBuffer[6]));
                if (virtualInputBuffer[5] > 30 && virtualInputBuffer[6] > 30) {
                    ++virtualSimultaneousTriggerReports;
                }
                virtualMinimumRightStickX =
                    (std::min)(virtualMinimumRightStickX, virtualInputBuffer[3]);
                virtualMaximumRightStickX =
                    (std::max)(virtualMaximumRightStickX, virtualInputBuffer[3]);
                virtualMinimumRightStickY =
                    (std::min)(virtualMinimumRightStickY, virtualInputBuffer[4]);
                virtualMaximumRightStickY =
                    (std::max)(virtualMaximumRightStickY, virtualInputBuffer[4]);
            }
        }
        if (!virtualDualSense->connected()) {
            disconnected = true;
            if (sessionControl) sessionControl->markInterrupted(asb::platform::SessionInterruption::VirtualDisconnected);
            break;
        }
        if (options.duration && std::chrono::steady_clock::now() - started >= *options.duration) break;
    }
    const auto runtimeMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    const auto trackingFinishedAt = std::chrono::steady_clock::now();
    // A feedback writer can notice unplugging before the input reader does.
    // Only classify it as physical loss after a successful enumeration proves
    // that this exact selected interface disappeared. Never infer it from an
    // arbitrary write error, nor from an explicit owner/user stop.
    if (sessionControl && !g_stopRequested.load(std::memory_order_relaxed) &&
        !globalSessionStop->stopRequested() && !sessionControl->stopRequested() &&
        (inputProxyFailed || controller->feedbackFailure())) {
        std::string enumerationError;
        const auto devices = asb::platform::enumerateHidDevices(enumerationError);
        if (enumerationError.empty() && std::none_of(devices.begin(), devices.end(),
            [&controller](const auto& candidate) { return candidate.path == controller->info().path; }))
            sessionControl->markInterrupted(asb::platform::SessionInterruption::PhysicalDisconnected);
        else if (!inputProxyFailed)
            sessionControl->markInterrupted(asb::platform::SessionInterruption::FeedbackLost);
    }
    mappedTouchpadHold.finish(trackingFinishedAt);
    virtualTouchpadHold.finish(trackingFinishedAt);
    if (audioProtectionFuture.valid()) audioProtectionOk = audioProtectionFuture.get();
    if (!audioProtectionOk) {
        std::cerr << "Warning: Windows default-audio protection failed: "
                  << audioProtectionError << '\n';
    }

    if (sessionControl) {
        std::string ignored;
        (void)sessionControl->publish(asb::platform::SessionPhase::Stopping, 0,
                                      "Bridge cleanup in progress.", ignored);
    }
    // Playnite Fullscreen regains focus as soon as the game stops. Clear the
    // last forwarded button state before detaching the virtual controller so a
    // held Cross/A press cannot become a new launch command in Playnite.
    std::string neutralizationError;
    const bool virtualInputNeutralized = virtualDualSense->updateInput(
        asb::dualsense::DualSenseInputState{}, neutralizationError);
    if (virtualInputNeutralized) {
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
    } else {
        std::cerr << "Warning: virtual input neutralization during cleanup failed: "
                  << neutralizationError << '\n';
    }
    virtualDualSense->close(); // joins the feedback callback before touching the HID device
    controller->quiesceFeedback(); // no queued effect may overtake the resets below
    const auto virtualStats = virtualDualSense->stats();
    const auto touchpadGestureStats = touchpadGestureMapper.stats();
    if (lightbarBridge) lightbarBridge->restore();
    const auto lightbarStats = lightbarBridge
        ? lightbarBridge->stats()
        : asb::dualsense::LightbarBridgeStats{};
    std::string rumbleResetError;
    const bool rumbleResetOk = controller->resetRumble(rumbleResetError);
    // Observe a stable release while the raw stream is still owned and live.
    const bool physicalControlsReleased = inputSource && waitForPhysicalControlsReleased(
        *inputSource, std::chrono::milliseconds(1500));
    std::string resetError;
    const bool resetOk = controller->resetTriggers(physicalAbsent, resetError);
    // Keep HidHide active until launch-capable controls have been released for
    // a short stable interval. The wait is bounded so disconnects and damaged
    // devices can never prevent restoration/uninstall.
    std::string profileRestoreError;
    bool profileRestored =
        restoreTemporaryApexProfile(profileRestoreError);
    std::string isolationRestoreError;
    const bool isolationRestored =
        physicalIsolation.restore(isolationRestoreError, physicalAbsent);
    // A successful watchdog-backed session restore also proves the saved
    // onboard profile was restored, even if the first in-process attempt failed.
    if (isolationRestored && profileRestoreOnExit) {
        profileRestored = true;
        profileRestoreOnExit->dismiss();
    }
    auto inputSourceStats = retiredInputStats;
    if (inputSource) accumulatePhysicalInputStats(inputSourceStats, inputSource->stats());
    const auto processUsageFinished = processUsageSnapshot();
    const double runtimeSeconds = runtimeMilliseconds > 0
        ? static_cast<double>(runtimeMilliseconds) / 1000.0
        : 0.0;
    const double physicalReportRateHz = runtimeSeconds > 0.0
        ? static_cast<double>(inputSourceStats.reports) / runtimeSeconds
        : 0.0;
    // The backend setter only runs when the physical state changes, while the
    // virtual USB controller keeps emitting complete HID reports. When the
    // verification monitor is enabled, report the observed HID cadence rather
    // than the (usually much lower) state-update cadence.
    const std::uint64_t measuredVirtualReports = virtualInputMonitor
        ? virtualInputReports
        : virtualStats.inputUpdates;
    const double virtualReportRateHz = runtimeSeconds > 0.0
        ? static_cast<double>(measuredVirtualReports) / runtimeSeconds
        : 0.0;
    const auto cpuDelta100ns = processUsageFinished.cpu100ns >= processUsageStarted.cpu100ns
        ? processUsageFinished.cpu100ns - processUsageStarted.cpu100ns
        : 0;
    const double cpuPercent = runtimeSeconds > 0.0
        ? (static_cast<double>(cpuDelta100ns) / 10000000.0) /
              runtimeSeconds / static_cast<double>(logicalProcessorCount()) * 100.0
        : 0.0;
    const auto lostInputReports = inputSourceStats.parseFailures +
        static_cast<std::uint64_t>(inputProxyFailed ? 1 : 0);

    if (!options.telemetryJson.empty()) {
        BridgeTelemetry telemetry{};
        telemetry.virtualStats = virtualStats;
        if (controllerCaps.pcmHaptics) {
            if (flydigiController) telemetry.apex6Stats = flydigiController->apex6Stats();
            telemetry.apex6AudioFormat = audioProtection.hapticFormat();
        }
        telemetry.physicalStats = inputSourceStats;
        telemetry.processUsage = processUsageFinished;
        telemetry.inputBackend = inputBackend;
        telemetry.independentTriggerStartupRecoveries = independentTriggerStartupRecoveries;
        telemetry.independentTriggerRuntimeRecoveries = independentTriggerRuntimeRecoveries;
        telemetry.physicalReattaches = physicalReattaches;
        telemetry.physicalLostMilliseconds = physicalLostTotal.count();
        telemetry.virtualInputMonitorEnabled = virtualInputMonitor != nullptr;
        telemetry.startupAttempts = startupResult.attempts;
        telemetry.virtualStartupProbes = virtualProbeReports;
        telemetry.initializationMilliseconds = initializationMilliseconds;
        telemetry.physicalInputInitializationMilliseconds =
            physicalInputInitializationMilliseconds;
        telemetry.virtualInputInitializationMilliseconds =
            virtualInputInitializationMilliseconds;
        telemetry.firmwareInitializationMilliseconds =
            firmwareInitializationMilliseconds;
        telemetry.isolationInitializationMilliseconds =
            isolationInitializationMilliseconds;
        telemetry.runtimeMilliseconds = runtimeMilliseconds;
        telemetry.latencyP50Us = forwardingLatency.percentile(50);
        telemetry.latencyP95Us = forwardingLatency.percentile(95);
        telemetry.latencyP99Us = forwardingLatency.percentile(99);
        telemetry.latencySamples = forwardingLatency.samples();
        telemetry.physicalReportRateHz = physicalReportRateHz;
        telemetry.virtualReportRateHz = virtualReportRateHz;
        telemetry.forwardedPhysicalReports = forwardedPhysicalReports;
        telemetry.keepaliveReports = keepaliveInputReports;
        telemetry.lostReports = lostInputReports;
        telemetry.coalescedReports = coalescedInputReports;
        telemetry.maximumSimultaneousTriggers = maximumSimultaneousTriggers;
        telemetry.simultaneousTriggerReports = simultaneousTriggerReports;
        telemetry.virtualMaximumSimultaneousTriggers =
            virtualMaximumSimultaneousTriggers;
        telemetry.virtualSimultaneousTriggerReports =
            virtualSimultaneousTriggerReports;
        telemetry.batteryPercent = lastPhysicalInput
            ? lastPhysicalInput->batteryPercent : initialInput.batteryPercent;
        telemetry.chargeState = lastPhysicalInput
            ? lastPhysicalInput->chargeState : initialInput.chargeState;
        const auto batteryTelemetry = controller->batteryTelemetry();
        if (batteryTelemetry.source) {
            telemetry.batteryKnown = true;
            telemetry.batterySource = *batteryTelemetry.source;
        } else if (inputBackend == "xinput-fallback") {
            telemetry.batteryKnown = true;
            telemetry.batterySource = "xinput";
        }
        telemetry.batteryRefreshes = batteryTelemetry.refreshes;
        telemetry.batteryRefreshFailures = batteryTelemetry.failures;
        telemetry.batteryRefreshSlowCalls = batteryTelemetry.slowCalls;
        telemetry.batteryRefreshMaxCallMicroseconds = batteryTelemetry.maximumCallMicroseconds;
        telemetry.batteryRefreshDisabled = batteryTelemetry.refreshDisabled;
        telemetry.cpuPercent = cpuPercent;

        std::string telemetryError;
        if (!writeBridgeTelemetryFile(
                options.telemetryJson, telemetry, telemetryError)) {
            std::cerr << "Warning: " << telemetryError << '\n';
        }
    }

    std::cout << "apex_routing="
              << controller->routingName() << '\n'
              << "virtual_backend=" << virtualStats.backendVersion << '\n'
              << "input_mode=mandatory-full-proxy\n"
              << "input_backend=" << inputBackend << '\n'
              << "input_event_driven=" << (inputSource && inputSource->eventDriven() ? "yes" : "no") << '\n'
              << "independent_trigger_startup_recoveries=" << independentTriggerStartupRecoveries << '\n'
              << "independent_trigger_runtime_recoveries=" << independentTriggerRuntimeRecoveries << '\n'
              << "physical_reattach_count=" << physicalReattaches << '\n'
              << "physical_lost_ms=" << physicalLostTotal.count() << '\n'
              << "input_vendor_reports=" << inputSourceStats.vendorReports << '\n'
              << "input_vendor_states=" << inputSourceStats.vendorStates << '\n'
              << "input_vendor_parse_failures="
              << inputSourceStats.vendorParseFailures << '\n'
              << "input_vendor_read_failures="
              << inputSourceStats.vendorReadFailures << '\n'
              << "input_vendor_max_gap_ms=" << inputSourceStats.vendorMaximumGapMs << '\n'
              << "input_vendor_stale_trigger_gaps="
              << inputSourceStats.vendorStaleTriggerGaps << '\n'
              << "input_trigger_source_switches="
              << inputSourceStats.triggerSourceSwitches << '\n'
              << "input_changes_sticks=" << inputSourceStats.activity.stickChanges << '\n'
              << "input_changes_l2=" << inputSourceStats.activity.l2Changes << '\n'
              << "input_changes_r2=" << inputSourceStats.activity.r2Changes << '\n'
              << "input_changes_buttons=" << inputSourceStats.activity.buttonChanges << '\n'
              << "input_changes_dpad=" << inputSourceStats.activity.dpadChanges << '\n'
              << "input_changes_imu=" << inputSourceStats.activity.imuChanges << '\n'
              << "input_l2_oscillations=" << inputSourceStats.activity.l2Oscillations << '\n'
              << "input_r2_oscillations=" << inputSourceStats.activity.r2Oscillations << '\n'
              << "input_button_bounces=" << inputSourceStats.activity.buttonBounces << '\n'
              << "input_trigger_button_bounces="
              << inputSourceStats.activity.triggerButtonBounces << '\n'
              << "input_bounced_buttons=0x" << std::hex << std::uppercase << std::setw(4)
              << std::setfill('0') << inputSourceStats.activity.bouncedButtons
              << std::dec << std::setfill(' ') << '\n'
              << "input_bounced_dpad=0x" << std::hex << std::uppercase
              << static_cast<unsigned>(inputSourceStats.activity.bouncedDpad)
              << std::dec << std::nouppercase << '\n'
              << "virtual_startup_attempts=" << startupResult.attempts << '\n'
              << "runtime_ms=" << runtimeMilliseconds << '\n'
              << "initialization_ms=" << initializationMilliseconds << '\n'
              << "initialization_physical_input_ms="
              << physicalInputInitializationMilliseconds << '\n'
              << "initialization_virtual_input_ms="
              << virtualInputInitializationMilliseconds << '\n'
              << "initialization_firmware_ms="
              << firmwareInitializationMilliseconds << '\n'
              << "initialization_isolation_ms="
              << isolationInitializationMilliseconds << '\n'
              << "backend_initialization_bootstrap_us="
              << virtualStats.initializationBootstrapUs << '\n'
              << "backend_initialization_server_us="
              << virtualStats.initializationServerUs << '\n'
              << "backend_initialization_bus_us="
              << virtualStats.initializationBusUs << '\n'
              << "backend_initialization_device_us="
              << virtualStats.initializationDeviceUs << '\n'
              << "backend_initialization_feedback_us="
              << virtualStats.initializationFeedbackUs << '\n'
              << "backend_initialization_input_us="
              << virtualStats.initializationInputUs << '\n'
              << "forward_latency_us_p50=" << forwardingLatency.percentile(50) << '\n'
              << "forward_latency_us_p95=" << forwardingLatency.percentile(95) << '\n'
              << "forward_latency_us_p99=" << forwardingLatency.percentile(99) << '\n'
              << "physical_report_rate_hz=" << std::fixed << std::setprecision(2)
              << physicalReportRateHz << '\n'
              << "virtual_report_rate_hz=" << virtualReportRateHz << '\n'
              << "cpu_percent_total=" << cpuPercent << std::defaultfloat << '\n'
              << "working_set_bytes=" << processUsageFinished.workingSetBytes << '\n'
              << "peak_working_set_bytes=" << processUsageFinished.peakWorkingSetBytes << '\n'
              << "input_reports_lost=" << lostInputReports << '\n'
              << "input_reports_coalesced=" << coalescedInputReports << '\n'
              << "input_keepalives=" << keepaliveInputReports << '\n'
              << "virtual_input_neutralized="
              << (virtualInputNeutralized ? "yes" : "no") << '\n'
              << "physical_controls_released_before_restore="
              << (physicalControlsReleased ? "yes" : "no") << '\n'
              << "apex_profile_requested="
              << (options.apexProfileSlot
                      ? std::to_string(*options.apexProfileSlot + 1)
                      : "none") << '\n'
              << "apex_profile_original="
              << (originalProfile
                      ? std::to_string(originalProfile->slot + 1)
                      : "unknown") << '\n'
              << "apex_profile_switch_acknowledged="
              << (profileSwitchAcknowledged ? "yes" : "no") << '\n'
              << "apex_profile_restored="
              << (profileRestored ? "yes" : "no") << '\n'
              << "input_updates=" << virtualStats.inputUpdates << '\n'
              << "dualsense_firmware_update="
              << (virtualFirmware ? hex16(virtualFirmware->updateVersion) : "unavailable")
              << '\n'
              << "dualsense_firmware_current="
              << (virtualFirmware && virtualFirmware->updateVersion >= 0x0630 ? "yes" : "no") << '\n'
              << "battery_percent="
              << static_cast<unsigned>(lastPhysicalInput ? lastPhysicalInput->batteryPercent : initialInput.batteryPercent) << '\n'
              << "charge_state="
              << static_cast<unsigned>(lastPhysicalInput ? lastPhysicalInput->chargeState : initialInput.chargeState)
              << '\n'
              << "dualsense_output_reports=" << virtualStats.outputReports << '\n'
              << "dualsense_trigger_reports=" << virtualStats.triggerReports << '\n'
              << "dualsense_rumble_reports=" << virtualStats.rumbleReports << '\n'
              << "dualsense_malformed_feedback_frames=" << virtualStats.malformedFrames << '\n'
              << "dualsense_unknown_feedback_frames=" << virtualStats.unknownFrames << '\n'
              << "audio_haptics_frames=" << virtualStats.audioHapticsFrames << '\n'
              << "audio_haptics_delivered=" << virtualStats.audioHapticsDelivered << '\n'
              << "audio_haptics_coalesced=" << virtualStats.audioHapticsCoalesced << '\n'
              << "audio_default_protection="
              << asb::platform::audioDefaultProtectionStatusName(audioProtection.status())
              << '\n'
              << "audio_default_roles_restored=" << audioProtection.restoredRoles() << '\n'
              << "input_samples=" << inputSamples << '\n'
              << "button_transitions=" << buttonTransitions << '\n'
              << "touchpad_click_presses=" << mappedTouchpadHold.presses() << '\n'
              << "maximum_touchpad_click_hold_ms="
              << mappedTouchpadHold.maximumHoldMilliseconds() << '\n'
              << "touchpad_gesture_profile="
              << asb::dualsense::touchpadGestureProfileName(options.touchpadProfile)
              << '\n'
              << "view_touchpad_gesture="
              << (options.touchpadProfile != asb::dualsense::TouchpadGestureProfile::None
                      ? "enabled" : "disabled") << '\n'
              << "view_touchpad_taps=" << touchpadGestureStats.replayedTaps << '\n'
              << "view_touchpad_swipes=" << touchpadGestureStats.swipes << '\n'
              << "touchpad_swipes_up=" << touchpadGestureStats.swipesByDirection[0] << '\n'
              << "touchpad_swipes_down=" << touchpadGestureStats.swipesByDirection[1] << '\n'
              << "touchpad_swipes_left=" << touchpadGestureStats.swipesByDirection[2] << '\n'
              << "touchpad_swipes_right=" << touchpadGestureStats.swipesByDirection[3] << '\n'
              << "seen_buttons=0x" << std::hex << std::uppercase << std::setw(4)
              << std::setfill('0') << seenButtons << std::dec << std::setfill(' ') << '\n'
              << "seen_dpad=0x" << std::hex << std::uppercase
              << static_cast<unsigned>(seenDpad) << std::dec << '\n'
              << "maximum_l2=" << static_cast<unsigned>(maximumL2) << '\n'
              << "maximum_r2=" << static_cast<unsigned>(maximumR2) << '\n'
              << "maximum_simultaneous_triggers="
              << static_cast<unsigned>(maximumSimultaneousTriggers) << '\n'
              << "simultaneous_trigger_reports="
              << simultaneousTriggerReports << '\n'
              << "right_stick_x_range="
              << static_cast<unsigned>(minimumRightStickX)
              << ',' << static_cast<unsigned>(maximumRightStickX) << '\n'
              << "right_stick_y_range="
              << static_cast<unsigned>(minimumRightStickY)
              << ',' << static_cast<unsigned>(maximumRightStickY) << '\n'
              << "virtual_input_monitor="
              << (virtualInputMonitor ? "enabled" : "disabled") << '\n'
              << "virtual_input_reports=" << virtualInputReports << '\n'
              << "virtual_seen_face=0x" << std::hex << std::uppercase
              << static_cast<unsigned>(virtualSeenFace) << std::dec << '\n'
              << "virtual_seen_shoulders=0x" << std::hex << std::uppercase
              << static_cast<unsigned>(virtualSeenShoulders) << std::dec << '\n'
              << "virtual_seen_system=0x" << std::hex << std::uppercase
              << static_cast<unsigned>(virtualSeenSystem) << std::dec << '\n'
              << "virtual_touchpad_click_presses=" << virtualTouchpadHold.presses() << '\n'
              << "virtual_maximum_touchpad_click_hold_ms="
              << virtualTouchpadHold.maximumHoldMilliseconds() << '\n'
              << "virtual_touch_starts=" << virtualTouchStarts << '\n'
              << "virtual_touch_active_reports=" << virtualTouchActiveReports << '\n'
              << "virtual_touch_movement_reports=" << virtualTouchMovementReports << '\n'
              << "virtual_touch_minimum_x="
              << (virtualTouchActiveReports == 0 ? 0 : virtualTouchMinimumX) << '\n'
              << "virtual_touch_maximum_x=" << virtualTouchMaximumX << '\n'
              << "virtual_touch_minimum_y="
              << (virtualTouchActiveReports == 0 ? 0 : virtualTouchMinimumY) << '\n'
              << "virtual_touch_maximum_y=" << virtualTouchMaximumY << '\n'
              << "virtual_seen_dpad_hats=0x" << std::hex << std::uppercase
              << virtualSeenDpadHats << std::dec << '\n'
              << "virtual_maximum_l2=" << static_cast<unsigned>(virtualMaximumL2) << '\n'
              << "virtual_maximum_r2=" << static_cast<unsigned>(virtualMaximumR2) << '\n'
              << "virtual_maximum_simultaneous_triggers="
              << static_cast<unsigned>(virtualMaximumSimultaneousTriggers) << '\n'
              << "virtual_simultaneous_trigger_reports="
              << virtualSimultaneousTriggerReports << '\n'
              << "virtual_right_stick_x_range="
              << (virtualInputReports == 0
                      ? 0 : static_cast<unsigned>(virtualMinimumRightStickX))
              << ',' << static_cast<unsigned>(virtualMaximumRightStickX) << '\n'
              << "virtual_right_stick_y_range="
              << (virtualInputReports == 0
                      ? 0 : static_cast<unsigned>(virtualMinimumRightStickY))
              << ',' << static_cast<unsigned>(virtualMaximumRightStickY) << '\n';
    controller->writeSummary(std::cout, asb::devices::SummarySection::Triggers);
    std::cout << "rumble_routing="
              << (controller->rumbleRouted() ? "enabled" : "disabled") << '\n'
              << "audio_haptics_routing="
              << (controller->rumbleRouted() ? "enabled" : "disabled") << '\n';
    controller->writeSummary(std::cout, asb::devices::SummarySection::Rumble);
    std::cout << "lightbar_routing=" << (lightbarBridge ? "enabled" : "disabled") << '\n';
    if (lightbarBridge) {
        std::cout << "lightbar_brightness=" << static_cast<unsigned>(lightbarBridge->brightness()) << '\n'
                  << "lightbar_stored_brightness=" << static_cast<unsigned>(lightbarBridge->storedBrightness()) << '\n'
                  << "lightbar_max_brightness=" << static_cast<unsigned>(lightbarBridge->maxBrightness()) << '\n'
                  << "lightbar_updates=" << lightbarStats.updates << '\n'
                  << "lightbar_writes=" << lightbarStats.writes << '\n'
                  << "lightbar_deduplicated=" << lightbarStats.deduplicated << '\n'
                  << "lightbar_write_failures=" << lightbarStats.writeFailures << '\n';
    }
    std::cout << "apex_original_restored="
              << (isolationRestored ? "yes" : "no") << '\n';
    controller->writeSummary(std::cout, asb::devices::SummarySection::Controller);
    if (!resetOk) {
        std::cerr << "WARNING: " << resetError
                  << "\nPower-cycle the controller before continuing.\n";
        return failSession(5, resetError);
    }
    if (!rumbleResetOk) {
        std::cerr << "WARNING: grip-rumble automatic stop failed: "
                  << rumbleResetError << "\nPower-cycle the controller before continuing.\n";
        return failSession(12, "Grip-rumble automatic stop failed: " + rumbleResetError);
    }
    if (!profileRestored) {
        const std::string message =
            "Could not restore the original " + profileModelName + " profile: " + profileRestoreError;
        std::cerr << "WARNING: " << message << "\nUse the controller's profile "
                     "shortcut to restore it manually.\n";
        return failSession(15, message);
    }
    if (!isolationRestored) {
        std::cerr << "WARNING: could not restore the original APEX session state: "
                  << isolationRestoreError
                  << "\nRun 'BeitongSenseBridge restore-controller-visibility' before playing without the bridge.\n";
        return failSession(11, "Could not restore the original APEX session state: " +
                                   isolationRestoreError);
    }
    if (const auto feedbackFailure = controller->feedbackFailure()) {
        std::cerr << feedbackFailure->message << '\n';
        return failSession(feedbackFailure->exitCode, feedbackFailure->message);
    }
    if (inputProxyFailed) {
        const std::string message =
            "Bridge stopped after a mandatory physical-input proxy failure: " +
            inputProxyError;
        std::cerr << message << '\n';
        return failSession(8, message);
    }
    if (disconnected) {
        constexpr std::string_view message = "The VIIPER feedback stream disconnected unexpectedly.";
        std::cerr << message << '\n';
        return failSession(7, message);
    }
    if (sessionControl &&
        !sessionControl->publish(asb::platform::SessionPhase::Stopped, 0,
                                 "Bridge stopped and controller state restored.", error)) {
        std::cerr << "Bridge session completion status failed: " << error << '\n';
        return 13;
    }
    std::cout << controller->stoppedMessage();
    return 0;
}

} // namespace asb::cli
