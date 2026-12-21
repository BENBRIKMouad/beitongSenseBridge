#pragma once

// BEITONG (Betop) KP70 / KP70C behind the device seam (T3.2 + T3.3).
// Spec: docs/protocol/betop-kp70.md. Every byte written to the pad comes from a
// BetopProtocol encoder; nothing here builds packets by hand.

#include "betop/BetopFeedbackTranslator.h"
#include "betop/BetopProtocol.h"
#include "core/DeviceInfo.h"
#include "devices/ControllerSelection.h"
#include "devices/PhysicalController.h"
#include "platform/HidTransport.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace asb::betop {

inline constexpr std::string_view kFamilyName = "betop";
// Firmware-update identity of the same pads. Never opened.
inline constexpr std::uint16_t kBootloaderVendorId = 0x20DD;
// The vendor collection (T1.2: matched exactly, not 0xFF00).
inline constexpr std::uint16_t kVendorUsagePage = 0x00FF;
inline constexpr std::uint16_t kVendorUsage = 0x0003;

struct TransportDeleter {
    void operator()(platform::HidTransport* transport) const noexcept;
};
using TransportPtr = std::unique_ptr<platform::HidTransport, TransportDeleter>;

// True only for VID 0x20BC, a PID in kModels, usage page 0x00FF and usage 0x0003.
[[nodiscard]] bool isVendorInterface(const HidDeviceInfo& info) noexcept;
// The vendor interfaces among `all`, in enumeration order. Fills an empty
// product string from the model table so 'list' names the pad.
[[nodiscard]] std::vector<HidDeviceInfo> selectCandidates(std::vector<HidDeviceInfo> all);
// "KP70", "KP70B", "KP70C", ... for display.
[[nodiscard]] std::string shortModelName(const ModelInfo& model);

struct Timing {
    // Minimum gap between the end of one write and the start of the next.
    // Values below 16 ms are raised to 16 ms (Betop's own SetHidWriteDelay).
    std::chrono::milliseconds writeSpacing{16};
    std::chrono::milliseconds keepaliveInterval{500};
    // A non-zero motor frame is re-sent at least this often (the app's refresh).
    std::chrono::milliseconds frameRefreshInterval{4000};
    // KP70C: a 0x56 trigger effect expires after a few seconds; Race, Gun and Shot are re-sent this often.
    std::chrono::milliseconds resistanceRefreshInterval{500};
    std::chrono::milliseconds batteryInterval{15000};
    std::chrono::milliseconds identityTimeout{600};
    unsigned identityAttempts = 3;
    std::chrono::milliseconds firmwareInfoTimeout{200};
};

struct LinkStats {
    std::uint64_t writes = 0;
    std::uint64_t vibrateWrites = 0;
    std::uint64_t frameRefreshes = 0;
    std::uint64_t pings = 0;
    std::uint64_t batteryPolls = 0;
    std::uint64_t writeFailures = 0;
    std::uint64_t pingReplies = 0;
    std::uint64_t baseInfoReplies = 0;
    std::uint64_t readFailures = 0;
    std::uint64_t maximumWriteUs = 0;
    MotorFrame lastFrame{};
    std::uint64_t triggerEffectWrites = 0;  // 0x56, KP70C only
    ResistancePair lastResistance{};
};

// Owns the vendor transport. Every write goes through one paced path, so all
// commands together keep >= writeSpacing between writes. While running, one
// writer thread pulls the newest motor frame each period (latest value wins,
// nothing queues), sends it when it changed or needs a refresh, and
// interleaves the keepalive ping and the battery poll. On the KP70C it also
// pulls the 0x56 trigger effect per side: sent when it changes, re-sent every
// resistanceRefreshInterval, and a None is sent twice then left alone.
class BetopLink {
public:
    using Clock = std::chrono::steady_clock;
    // Called on the writer thread once per period with the current time.
    using FrameSource = std::function<MotorFrame(Clock::time_point)>;
    // Called on the writer thread once per period (KP70C only).
    using ResistanceSource = std::function<ResistancePair(Clock::time_point)>;

    BetopLink(TransportPtr transport, const ModelInfo& model, Timing timing);
    ~BetopLink();
    BetopLink(const BetopLink&) = delete;
    BetopLink& operator=(const BetopLink&) = delete;

    [[nodiscard]] const HidDeviceInfo& info() const noexcept { return info_; }
    [[nodiscard]] const ModelInfo& model() const noexcept { return *model_; }
    [[nodiscard]] const Timing& timing() const noexcept { return timing_; }

    // Synchronous paced write of one encoded packet.
    bool send(const std::optional<Packet>& packet, std::string& error);
    bool sendVibrate(const MotorFrame& frame, std::string& error);
    // Zero vibrate twice, like the Betop app's stop.
    bool sendStop(std::string& error);
    // One 0x56 trigger effect (KP70C). Refused for the KP70 family and for invalid effects.
    bool sendTriggerEffect(ResistanceSide side, const ResistanceEffect& effect, std::string& error);
    // None to both triggers, twice. Does nothing (and succeeds) on the KP70 family.
    bool sendTriggerClear(std::string& error);
    // The KP70C family drives its triggers with 0x56; the KP70 family is untested with it.
    [[nodiscard]] bool supportsResistance() const noexcept { return model_->family == Family::Kp70c; }
    [[nodiscard]] bool isOpen() const;
    // Stops the writer and closes the transport. info() and model() keep describing the lost pad.
    void close() noexcept;
    // Continues on the transport of `verified`, a link whose pad has already answered.
    void adopt(BetopLink& verified);
    platform::HidReadStatus read(std::span<std::uint8_t> report,
                                 std::chrono::milliseconds timeout, std::size_t& bytesRead,
                                 std::string& error);

    bool start(FrameSource source, std::string& error);
    bool start(FrameSource source, ResistanceSource resistance, std::string& error);
    void stop() noexcept;
    [[nodiscard]] bool running() const noexcept { return running_.load(); }

    // Set once repeated writes failed; the writer has stopped by then.
    // Cleared by start().
    [[nodiscard]] std::optional<std::string> failure() const;

    [[nodiscard]] std::optional<BaseInfo> latestBaseInfo() const;
    [[nodiscard]] std::uint64_t baseInfoGeneration() const noexcept {
        return baseInfoGeneration_.load();
    }
    // Decodes one reply read on the vendor collection (identity or writer drain).
    void observeReply(std::span<const std::uint8_t> reply);
    [[nodiscard]] LinkStats stats() const;

private:
    enum class WriteKind { Vibrate, Trigger, Ping, BatteryPoll, Other };
    bool sendLocked(const Packet& packet, WriteKind kind, std::string& error);
    void writerLoop();
    void step(Clock::time_point now);
    void drainReplies();
    void recordWriteOutcome(bool ok, const std::string& error);

    TransportPtr transport_;
    HidDeviceInfo info_;
    const ModelInfo* model_;
    Timing timing_;

    mutable std::mutex ioMutex_;
    std::optional<Clock::time_point> lastWriteEndedAt_;

    std::thread writer_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    FrameSource source_;
    ResistanceSource resistanceSource_;
    // Writer-thread state (touched only by the writer while it runs).
    MotorFrame lastSentFrame_{};
    Clock::time_point lastFrameSentAt_{};
    Clock::time_point nextPingAt_{};
    Clock::time_point nextBatteryAt_{};
    Clock::time_point expectRepliesUntil_{};
    bool lastWasMotor_ = false;  // the last write was feedback (motor frame or trigger effect)
    bool lastFeedbackWasMotor_ = false;
    std::array<ResistanceEffect, 2> lastSentResistance_{};
    std::array<Clock::time_point, 2> resistanceSentAt_{};
    std::array<bool, 2> noneRepeatPending_{};
    std::size_t lastResistanceSide_ = 1;
    unsigned consecutiveFailures_ = 0;

    mutable std::mutex stateMutex_;
    std::optional<std::string> failure_;
    std::optional<BaseInfo> latestBaseInfo_;
    std::atomic<std::uint64_t> baseInfoGeneration_{0};
    LinkStats stats_{};
};

// What the family needs from the platform. Tests replace these with fakes.
struct Environment {
    Timing timing{};
    std::function<std::vector<HidDeviceInfo>(std::string& error)> enumerate;
    std::function<TransportPtr(const HidDeviceInfo& info, std::string& error)> openTransport;
    std::function<std::unique_ptr<platform::PhysicalInputSource>(
        const HidDeviceInfo& vendorInterface, std::optional<unsigned int> xinputIndex,
        std::string& error)>
        openInput;
};

// Real HID enumeration, HID transports and the XInput input source.
[[nodiscard]] Environment platformEnvironment();

class BetopController final : public devices::PhysicalController {
public:
    // Verifies `transport` is a Betop vendor interface (refuses anything else
    // before writing a byte), then asks for base info (0x15). Sets
    // identityUnanswered when the pad opened but never answered.
    [[nodiscard]] static std::unique_ptr<BetopController> open(
        TransportPtr transport, const std::function<bool()>& shouldStop, std::string& error,
        bool& identityUnanswered, Environment environment = platformEnvironment());

    ~BetopController() override;
    BetopController(const BetopController&) = delete;
    BetopController& operator=(const BetopController&) = delete;

    [[nodiscard]] const BetopLink& link() const noexcept { return link_; }
    [[nodiscard]] std::optional<FwInfo> firmware() const noexcept { return firmware_; }

    [[nodiscard]] std::string_view familyName() const noexcept override { return kFamilyName; }
    [[nodiscard]] devices::ControllerCaps caps() const noexcept override;
    [[nodiscard]] const HidDeviceInfo& info() const override { return link_.info(); }
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] std::string connectionName() const override;
    [[nodiscard]] std::string selectionSummary() const override;
    [[nodiscard]] std::optional<devices::BatteryState> battery() const override;
    void writeIdentity(std::ostream& out) const override;

    [[nodiscard]] std::unique_ptr<platform::PhysicalInputSource> openInput(
        std::optional<unsigned int> xinputIndex, std::string& error) override;
    void beginRuntime(Clock::time_point now) override;
    void tick(Clock::time_point now, platform::PhysicalInputSource& input,
              std::ostream& warnings) override;
    [[nodiscard]] devices::BatteryTelemetry batteryTelemetry() const override;

    // The lost pad on its old interface or, when it was the only controller, the same model on
    // the other connection (cable plugged in while playing over the dongle, or back).
    bool reacquire(const HidDeviceInfo& lostInterface, bool singleControllerSession,
                   const std::function<bool()>& shouldStop, std::string& error) override;
    void releaseTransport() noexcept override;

    [[nodiscard]] std::optional<devices::BaselineFailure> establishFeedbackBaseline(
        bool routeRumble) override;
    [[nodiscard]] std::optional<devices::BaselineFailure> restoreFeedbackBaseline() override;
    void createFeedback(const devices::FeedbackSettings& settings,
                        const dualsense::DualSenseInputState& initial) override;
    void releaseFeedback() noexcept override;
    void handleFeedback(const dualsense::DualSenseFeedback& feedback) override;
    void updateTriggerPositions(std::uint8_t left, std::uint8_t right) override;
    bool setTriggerMotorOverride(std::optional<devices::TriggerMotorLevels> levels) override;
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
    BetopController(TransportPtr transport, const ModelInfo& model, Environment environment);

    // Stops the writer, then sends zero vibrate twice (and on the KP70C clears both
    // triggers) on destruction while armed.
    class MotorStopGuard {
    public:
        explicit MotorStopGuard(BetopLink& link) noexcept : link_(&link) {}
        ~MotorStopGuard();
        MotorStopGuard(const MotorStopGuard&) = delete;
        MotorStopGuard& operator=(const MotorStopGuard&) = delete;
        void dismiss() noexcept { link_ = nullptr; }

    private:
        BetopLink* link_;
    };

    // One attempt on one returning interface. Changes nothing unless the pad answers and sends input.
    bool reacquireOn(const HidDeviceInfo& info, const std::function<bool()>& shouldStop,
                     std::string& error);
    bool startWriter(std::string& cause);
    bool stopMotors(std::string& error);
    bool clearTriggers(std::string& error);
    [[nodiscard]] MotorFrame nextFrame(Clock::time_point now);
    [[nodiscard]] ResistancePair nextResistance(Clock::time_point now);

    // Destroyed in reverse order: stop guard (stops the writer, zeros the
    // motors), translator, then the link and its transport.
    BetopLink link_;
    Environment environment_;
    BaseInfo identityBaseInfo_{};
    std::optional<FwInfo> firmware_;
    devices::FeedbackSettings settings_{};
    bool routeRumble_ = false;
    std::optional<unsigned int> xinputIndex_;  // as last requested through openInput()
    std::uint64_t batteryGenerationSeen_ = 0;

    mutable std::mutex translatorMutex_;
    std::unique_ptr<FeedbackTranslator> translator_;
    bool translating_ = false;
    std::optional<devices::TriggerMotorLevels> triggerOverride_;

    std::unique_ptr<MotorStopGuard> stopGuard_;
    std::string writeFailure_;
};

// Registration entry for devices/ControllerRegistry.cpp.
[[nodiscard]] devices::ControllerFamily controllerFamily();
[[nodiscard]] devices::ControllerFamily controllerFamily(Environment environment);

} // namespace asb::betop
