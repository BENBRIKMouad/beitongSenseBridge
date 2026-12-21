#include "betop/BetopController.h"

#include "cli/PhysicalReattach.h"
#include "dualsense/DualSenseInput.h"
#include "platform/PhysicalInputSource.h"

#include <algorithm>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace asb::betop {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kMinimumWriteSpacing = std::chrono::milliseconds(16);
// Replies to a ping or battery poll are read for this long after the request.
constexpr auto kReplyWindow = std::chrono::milliseconds(250);
constexpr std::size_t kMaximumDrainPerPeriod = 8;
constexpr std::size_t kMaximumStaleDrain = 64;
constexpr std::size_t kMaximumIdentityReads = 4096;
constexpr auto kIdentityReadSlice = std::chrono::milliseconds(100);
constexpr unsigned kWriteFailuresBeforeStop = 3;

// Sleeps until a deadline without spinning. On Windows a high-resolution
// waitable timer keeps the 16 ms pacing near 16 ms instead of the 15.6 ms
// scheduler tick doubling it.
class DeadlineSleeper {
public:
    DeadlineSleeper() noexcept {
#ifdef _WIN32
        constexpr DWORD kHighResolution = 0x00000002;
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, kHighResolution,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!timer_) {
            timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0,
                                            TIMER_MODIFY_STATE | SYNCHRONIZE);
        }
#endif
    }
    ~DeadlineSleeper() {
#ifdef _WIN32
        if (timer_) CloseHandle(timer_);
#endif
    }
    DeadlineSleeper(const DeadlineSleeper&) = delete;
    DeadlineSleeper& operator=(const DeadlineSleeper&) = delete;

    void sleepUntil(Clock::time_point deadline) noexcept {
        while (Clock::now() < deadline) {
#ifdef _WIN32
            if (timer_) {
                const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    deadline - Clock::now()).count();
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>((std::max<long long>(remaining, 0) + 99) / 100);
                if (due.QuadPart == 0) due.QuadPart = -1;
                if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) &&
                    WaitForSingleObject(timer_, INFINITE) == WAIT_OBJECT_0) {
                    continue;
                }
            }
#endif
            std::this_thread::sleep_until(deadline);
        }
    }

private:
#ifdef _WIN32
    HANDLE timer_ = nullptr;
#endif
};

std::string hex(unsigned value, int width) {
    std::ostringstream out;
    out << "0x" << std::hex << std::uppercase << std::setw(width) << std::setfill('0') << value;
    return out.str();
}

std::chrono::milliseconds clampedSpacing(std::chrono::milliseconds spacing) noexcept {
    return std::max(spacing, kMinimumWriteSpacing);
}

std::uint8_t batteryPercent(const BaseInfo& info) noexcept {
    return static_cast<std::uint8_t>(std::min<unsigned>(info.batLevel, 100));
}

bool charging(const BaseInfo& info) noexcept {
    return info.chargeState == 1;
}

std::vector<std::uint8_t> inputBuffer(const HidDeviceInfo& info) {
    return std::vector<std::uint8_t>(
        std::max<std::size_t>(kDefaultFrameLength, info.inputReportLength), 0);
}

bool cancelled(const std::function<bool()>& shouldStop) {
    return shouldStop && shouldStop();
}

// Discards a bounded amount of input queued before the identity exchange.
bool drainStaleInput(BetopLink& link, std::string& error) {
    auto buffer = inputBuffer(link.info());
    for (std::size_t count = 0; count < kMaximumStaleDrain; ++count) {
        std::size_t bytesRead = 0;
        std::string readError;
        const auto status = link.read(buffer, std::chrono::milliseconds(0), bytesRead, readError);
        if (status == platform::HidReadStatus::Timeout) return true;
        if (status == platform::HidReadStatus::Error) {
            error = "Could not drain stale Betop input before the identity check: " + readError;
            return false;
        }
    }
    return true;
}

enum class ReplyWait { Matched, TimedOut, Failed };

// Reads replies until `matches` accepts one or the deadline passes.
template <typename Match>
ReplyWait awaitReply(BetopLink& link, std::chrono::milliseconds timeout,
                     const std::function<bool()>& shouldStop, Match&& matches,
                     std::string& error) {
    auto buffer = inputBuffer(link.info());
    const auto deadline = Clock::now() + timeout;
    for (std::size_t count = 0; count < kMaximumIdentityReads; ++count) {
        const auto now = Clock::now();
        if (now >= deadline) break;
        auto slice = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        slice = std::clamp(slice, std::chrono::milliseconds(1), kIdentityReadSlice);
        std::size_t bytesRead = 0;
        std::string readError;
        const auto status = link.read(buffer, slice, bytesRead, readError);
        if (cancelled(shouldStop)) {
            error = "Identity check cancelled by a stop request";
            return ReplyWait::Failed;
        }
        if (status == platform::HidReadStatus::Error) {
            error = "Could not read the Betop reply: " + readError;
            return ReplyWait::Failed;
        }
        if (status == platform::HidReadStatus::Timeout) continue;
        const auto reply = std::span<const std::uint8_t>(buffer.data(), bytesRead);
        link.observeReply(reply);
        if (matches(reply)) return ReplyWait::Matched;
    }
    return ReplyWait::TimedOut;
}

std::optional<BaseInfo> requestBaseInfo(BetopLink& link, const std::function<bool()>& shouldStop,
                                        std::string& error, bool& unanswered) {
    unanswered = false;
    if (!drainStaleInput(link, error)) return std::nullopt;
    const auto attempts = std::max(link.timing().identityAttempts, 1U);
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (cancelled(shouldStop)) {
            error = "Identity check cancelled by a stop request";
            return std::nullopt;
        }
        std::string writeError;
        if (!link.send(getBaseInfo(), writeError)) {
            error = "Could not send the read-only Betop base-info request (0x15): " + writeError;
            return std::nullopt;
        }
        std::optional<BaseInfo> decoded;
        const auto wait = awaitReply(
            link, link.timing().identityTimeout, shouldStop,
            [&decoded](std::span<const std::uint8_t> reply) {
                decoded = decodeBaseInfo(reply);
                return decoded.has_value();
            },
            error);
        if (wait == ReplyWait::Failed) return std::nullopt;
        if (decoded) return decoded;
    }
    unanswered = true;
    error = "No Betop base-info (0x15) reply arrived after " + std::to_string(attempts) +
            " attempts; wake the controller and close the Betop apps (betopgame.exe, "
            "aipan70.exe, newAIPan.exe) before retrying";
    return std::nullopt;
}

// Best effort: identity is already established, so failures are ignored.
std::optional<FwInfo> requestFirmwareInfo(BetopLink& link,
                                          const std::function<bool()>& shouldStop) {
    std::string ignored;
    if (!link.send(getFwInfo(), ignored)) return std::nullopt;
    std::optional<FwInfo> decoded;
    (void)awaitReply(
        link, link.timing().firmwareInfoTimeout, shouldStop,
        [&decoded](std::span<const std::uint8_t> reply) {
            decoded = decodeFwInfo(reply);
            return decoded.has_value();
        },
        ignored);
    return decoded;
}

// XInput reports a wired pad (and possibly the dongle) as 100 % full on its own
// 15 s poll. The pad's 0x15 level is the real one, so it wins in every state.
class BatteryOverridingInput final : public platform::PhysicalInputSource {
public:
    BatteryOverridingInput(std::unique_ptr<platform::PhysicalInputSource> inner,
                           devices::BatteryState initial)
        : inner_(std::move(inner)), percent_(initial.percent), charge_(initial.chargeState) {}

    platform::PhysicalInputStatus waitForState(dualsense::DualSenseInputState& state,
                                               std::chrono::milliseconds timeout,
                                               std::string& error) override {
        const auto status = inner_->waitForState(state, timeout, error);
        if (status == platform::PhysicalInputStatus::State) {
            state.batteryPercent = percent_.load();
            state.chargeState = charge_.load();
        }
        return status;
    }
    std::string_view backendName() const noexcept override { return inner_->backendName(); }
    bool eventDriven() const noexcept override { return inner_->eventDriven(); }
    platform::PhysicalInputSourceStats stats() const noexcept override { return inner_->stats(); }
    bool requiresIndependentTriggers() const noexcept override {
        return inner_->requiresIndependentTriggers();
    }
    bool independentTriggersReady() const noexcept override {
        return inner_->independentTriggersReady();
    }
    void setBatteryState(std::uint8_t batteryPercent, std::uint8_t chargeState) noexcept override {
        percent_.store(batteryPercent);
        charge_.store(chargeState);
        inner_->setBatteryState(batteryPercent, chargeState);
    }

private:
    std::unique_ptr<platform::PhysicalInputSource> inner_;
    std::atomic<std::uint8_t> percent_;
    std::atomic<std::uint8_t> charge_;
};

} // namespace

// ---- Enumeration -------------------------------------------------------------

void TransportDeleter::operator()(platform::HidTransport* transport) const noexcept {
    platform::destroyHidTransport(transport);
}

bool isVendorInterface(const HidDeviceInfo& info) noexcept {
    return info.vendorId == kVendorId && findModel(info.vendorId, info.productId) != nullptr &&
           info.usagePage == kVendorUsagePage && info.usage == kVendorUsage;
}

std::string shortModelName(const ModelInfo& model) {
    std::string_view id = model.modelId;
    if (id.starts_with("BTP-")) id.remove_prefix(4);
    // BTP-KP70A is sold as plain "KP70".
    if (id == "KP70A") return "KP70";
    return std::string(id);
}

std::vector<HidDeviceInfo> selectCandidates(std::vector<HidDeviceInfo> all) {
    std::vector<HidDeviceInfo> candidates;
    for (auto& info : all) {
        if (!isVendorInterface(info)) continue;
        if (info.product.empty()) {
            const auto* model = findModel(info.vendorId, info.productId);
            const auto name = "Betop " + shortModelName(*model) +
                              (model->isDongle ? " (2.4 GHz dongle)" : " (wired)");
            info.product.assign(name.begin(), name.end());
        }
        candidates.push_back(std::move(info));
    }
    return candidates;
}

// ---- Link ----------------------------------------------------------------------

BetopLink::BetopLink(TransportPtr transport, const ModelInfo& model, Timing timing)
    : transport_(std::move(transport)), model_(&model), timing_(timing) {
    timing_.writeSpacing = clampedSpacing(timing_.writeSpacing);
    if (transport_) info_ = transport_->info();
}

BetopLink::~BetopLink() {
    stop();
}

bool BetopLink::send(const std::optional<Packet>& packet, std::string& error) {
    if (!packet) {
        error = "BetopProtocol refused to encode the command";
        return false;
    }
    std::lock_guard lock(ioMutex_);
    return sendLocked(*packet, WriteKind::Other, error);
}

bool BetopLink::sendVibrate(const MotorFrame& frame, std::string& error) {
    const auto packet = setVibrate(frame.gripLeft, frame.gripRight, frame.triggerLeft,
                                   frame.triggerRight, model_->family);
    if (!packet) {
        error = "BetopProtocol refused to encode the vibrate command";
        return false;
    }
    std::lock_guard lock(ioMutex_);
    return sendLocked(*packet, WriteKind::Vibrate, error);
}

bool BetopLink::sendStop(std::string& error) {
    bool ok = true;
    for (int i = 0; i < 2; ++i) {
        std::string writeError;
        if (!sendVibrate(MotorFrame{}, writeError)) {
            if (ok) error = writeError;
            ok = false;
        }
    }
    return ok;
}

bool BetopLink::sendTriggerEffect(ResistanceSide side, const ResistanceEffect& effect, std::string& error) {
    if (!supportsResistance()) {
        error = "0x56 trigger effects are only sent to the KP70C family";
        return false;
    }
    const auto packet = setTriggerEffect(side, effect);
    if (!packet) {
        error = "BetopProtocol refused to encode the trigger effect";
        return false;
    }
    bool ok = false;
    {
        std::lock_guard lock(ioMutex_);
        ok = sendLocked(*packet, WriteKind::Trigger, error);
    }
    if (ok) {
        std::lock_guard lock(stateMutex_);
        (side == ResistanceSide::Left ? stats_.lastResistance.left : stats_.lastResistance.right) = effect;
    }
    return ok;
}

bool BetopLink::sendTriggerClear(std::string& error) {
    if (!supportsResistance()) return true;
    bool ok = true;
    for (int i = 0; i < 2; ++i) {
        for (const auto side : {ResistanceSide::Left, ResistanceSide::Right}) {
            std::string writeError;
            if (!sendTriggerEffect(side, ResistanceEffect{}, writeError)) {
                if (ok) error = writeError;
                ok = false;
            }
        }
    }
    return ok;
}

bool BetopLink::sendLocked(const Packet& packet, WriteKind kind, std::string& error) {
    if (!transport_ || !transport_->isOpen()) {
        error = "The Betop vendor interface is not open";
        return false;
    }
    const auto frame = packet.frame();
    // Defence in depth: BetopProtocol already refuses these.
    if (frame.size() != kDefaultFrameLength || frame[0] != kReportId || !isAllowed(frame[1])) {
        error = "Refusing a Betop packet outside the allow-list";
        return false;
    }
    if (lastWriteEndedAt_ && Clock::now() < *lastWriteEndedAt_ + timing_.writeSpacing) {
        DeadlineSleeper sleeper;
        sleeper.sleepUntil(*lastWriteEndedAt_ + timing_.writeSpacing);
    }
    const auto started = Clock::now();
    const bool ok = transport_->writeOutputReport(frame, error);
    const auto ended = Clock::now();
    lastWriteEndedAt_ = ended;

    std::lock_guard lock(stateMutex_);
    ++stats_.writes;
    if (!ok) ++stats_.writeFailures;
    stats_.maximumWriteUs = std::max<std::uint64_t>(
        stats_.maximumWriteUs, static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(ended - started).count()));
    if (ok) {
        switch (kind) {
        case WriteKind::Vibrate:
            ++stats_.vibrateWrites;
            stats_.lastFrame = MotorFrame{frame[2], frame[3], frame[4], frame[5]};
            break;
        case WriteKind::Trigger: ++stats_.triggerEffectWrites; break;
        case WriteKind::Ping: ++stats_.pings; break;
        case WriteKind::BatteryPoll: ++stats_.batteryPolls; break;
        case WriteKind::Other: break;
        }
    }
    return ok;
}

bool BetopLink::isOpen() const {
    std::lock_guard lock(ioMutex_);
    return transport_ && transport_->isOpen();
}

void BetopLink::close() noexcept {
    stop();
    std::lock_guard lock(ioMutex_);
    transport_.reset();
}

void BetopLink::adopt(BetopLink& verified) {
    stop();
    verified.stop();
    const auto baseInfo = verified.latestBaseInfo();
    std::scoped_lock lock(ioMutex_, stateMutex_);
    transport_ = std::move(verified.transport_);
    info_ = verified.info_;
    model_ = verified.model_;
    lastWriteEndedAt_ = verified.lastWriteEndedAt_;  // keeps the write spacing
    failure_.reset();
    latestBaseInfo_ = baseInfo;
    baseInfoGeneration_.fetch_add(1);
}

platform::HidReadStatus BetopLink::read(std::span<std::uint8_t> report,
                                        std::chrono::milliseconds timeout,
                                        std::size_t& bytesRead, std::string& error) {
    bytesRead = 0;
    std::lock_guard lock(ioMutex_);
    if (!transport_ || !transport_->isOpen()) {
        error = "The Betop vendor interface is not open";
        return platform::HidReadStatus::Error;
    }
    return transport_->readInputReport(report, timeout, bytesRead, error);
}

void BetopLink::observeReply(std::span<const std::uint8_t> reply) {
    if (const auto base = decodeBaseInfo(reply)) {
        std::lock_guard lock(stateMutex_);
        latestBaseInfo_ = *base;
        ++stats_.baseInfoReplies;
        baseInfoGeneration_.fetch_add(1);
    } else if (decodePingReply(reply)) {
        std::lock_guard lock(stateMutex_);
        ++stats_.pingReplies;
    }
}

bool BetopLink::start(FrameSource source, std::string& error) {
    return start(std::move(source), {}, error);
}

bool BetopLink::start(FrameSource source, ResistanceSource resistance, std::string& error) {
    if (running_.load()) return true;
    if (writer_.joinable()) writer_.join();  // a writer that stopped after write failures
    if (!transport_ || !transport_->isOpen()) {
        error = "The Betop vendor interface is not open";
        return false;
    }
    {
        std::lock_guard lock(stateMutex_);
        failure_.reset();
    }
    source_ = std::move(source);
    resistanceSource_ = supportsResistance() ? std::move(resistance) : ResistanceSource{};
    const auto now = Clock::now();
    // The baseline already put the motors at zero and cleared both triggers.
    lastSentFrame_ = MotorFrame{};
    lastSentResistance_ = {};
    resistanceSentAt_ = {now, now};
    noneRepeatPending_ = {};
    lastFeedbackWasMotor_ = false;
    lastResistanceSide_ = 1;
    lastFrameSentAt_ = now;
    nextPingAt_ = now;
    nextBatteryAt_ = now + timing_.batteryInterval;
    expectRepliesUntil_ = now;
    lastWasMotor_ = false;
    consecutiveFailures_ = 0;
    stopRequested_.store(false);
    running_.store(true);
    try {
        writer_ = std::thread([this] { writerLoop(); });
    } catch (const std::exception& exception) {
        running_.store(false);
        error = exception.what();
        return false;
    }
    return true;
}

void BetopLink::stop() noexcept {
    stopRequested_.store(true);
    if (writer_.joinable()) writer_.join();
    running_.store(false);
}

std::optional<std::string> BetopLink::failure() const {
    std::lock_guard lock(stateMutex_);
    return failure_;
}

std::optional<BaseInfo> BetopLink::latestBaseInfo() const {
    std::lock_guard lock(stateMutex_);
    return latestBaseInfo_;
}

LinkStats BetopLink::stats() const {
    std::lock_guard lock(stateMutex_);
    return stats_;
}

void BetopLink::writerLoop() {
    DeadlineSleeper sleeper;
    auto lastPeriodAt = Clock::now() - timing_.writeSpacing;
    while (!stopRequested_.load()) {
        auto next = lastPeriodAt + timing_.writeSpacing;
        {
            std::lock_guard lock(ioMutex_);
            if (lastWriteEndedAt_) next = std::max(next, *lastWriteEndedAt_ + timing_.writeSpacing);
        }
        sleeper.sleepUntil(next);
        if (stopRequested_.load()) break;
        const auto now = Clock::now();
        lastPeriodAt = now;
        step(now);
        if (consecutiveFailures_ >= kWriteFailuresBeforeStop) break;
    }
    running_.store(false);
}

void BetopLink::step(Clock::time_point now) {
    const MotorFrame frame = source_ ? source_(now) : MotorFrame{};
    const bool changed = frame != lastSentFrame_;
    const bool refresh = !changed && frame != MotorFrame{} &&
                         now - lastFrameSentAt_ >= timing_.frameRefreshInterval;
    const bool motorWanted = changed || refresh;

    // KP70C trigger effects: an invalid effect is never sent (it becomes None).
    std::array<ResistanceEffect, 2> effects{};
    if (resistanceSource_) {
        const auto pair = resistanceSource_(now);
        effects = {pair.left, pair.right};
        for (auto& effect : effects) {
            if (!isValidResistance(effect)) effect = {};
        }
    }
    const auto sideWanted = [&](std::size_t side) {
        if (!resistanceSource_) return false;
        const auto& effect = effects[side];
        if (effect != lastSentResistance_[side]) return true;
        if (effect.type == ResistanceType::None) return noneRepeatPending_[side];
        return now - resistanceSentAt_[side] >= timing_.resistanceRefreshInterval;
    };
    const std::array<bool, 2> triggerWanted{sideWanted(0), sideWanted(1)};
    const bool resistanceWanted = triggerWanted[0] || triggerWanted[1];
    const bool feedbackWanted = motorWanted || resistanceWanted;

    const bool pingDue = now >= nextPingAt_;
    const bool batteryDue = now >= nextBatteryAt_;
    // Feedback (motor frames and trigger effects) goes first, but never twice in a row
    // while a ping or a battery poll is due, so a busy effect cannot starve the keepalive.
    // Motor frames and trigger effects take turns, and so do the two triggers.
    const bool controlTurn = (pingDue || batteryDue) && (!feedbackWanted || lastWasMotor_);

    std::string error;
    if (controlTurn) {
        const auto packet = pingDue ? ping() : getBaseInfo();
        bool ok = false;
        if (packet) {
            std::lock_guard lock(ioMutex_);
            ok = sendLocked(*packet, pingDue ? WriteKind::Ping : WriteKind::BatteryPoll, error);
        } else {
            error = "BetopProtocol refused to encode a control command";
        }
        if (pingDue) {
            nextPingAt_ = now + timing_.keepaliveInterval;
        } else {
            nextBatteryAt_ = now + timing_.batteryInterval;
        }
        lastWasMotor_ = false;
        expectRepliesUntil_ = now + kReplyWindow;
        recordWriteOutcome(ok, error);
    } else if (resistanceWanted && (!motorWanted || lastFeedbackWasMotor_)) {
        const std::size_t side = triggerWanted[0] && (!triggerWanted[1] || lastResistanceSide_ == 1) ? 0 : 1;
        const auto& effect = effects[side];
        const bool wasChange = effect != lastSentResistance_[side];
        const bool ok = sendTriggerEffect(static_cast<ResistanceSide>(side), effect, error);
        if (ok) {
            // A new None goes out twice: once now, once more on the next turn.
            noneRepeatPending_[side] = effect.type == ResistanceType::None && wasChange;
            lastSentResistance_[side] = effect;
            resistanceSentAt_[side] = now;
        }
        lastResistanceSide_ = side;
        lastFeedbackWasMotor_ = false;
        lastWasMotor_ = true;
        recordWriteOutcome(ok, error);
    } else if (motorWanted) {
        const bool ok = sendVibrate(frame, error);
        if (ok) {
            lastSentFrame_ = frame;
            lastFrameSentAt_ = now;
            if (refresh) {
                std::lock_guard lock(stateMutex_);
                ++stats_.frameRefreshes;
            }
        }
        lastFeedbackWasMotor_ = true;
        lastWasMotor_ = true;
        recordWriteOutcome(ok, error);
    }
    if (now < expectRepliesUntil_) drainReplies();
}

void BetopLink::drainReplies() {
    auto buffer = inputBuffer(info_);
    for (std::size_t count = 0; count < kMaximumDrainPerPeriod; ++count) {
        std::size_t bytesRead = 0;
        std::string error;
        const auto status = read(buffer, std::chrono::milliseconds(0), bytesRead, error);
        if (status == platform::HidReadStatus::Timeout) return;
        if (status == platform::HidReadStatus::Error) {
            std::lock_guard lock(stateMutex_);
            ++stats_.readFailures;
            return;
        }
        observeReply(std::span<const std::uint8_t>(buffer.data(), bytesRead));
    }
}

void BetopLink::recordWriteOutcome(bool ok, const std::string& error) {
    if (ok) {
        consecutiveFailures_ = 0;
        return;
    }
    if (++consecutiveFailures_ < kWriteFailuresBeforeStop) return;
    std::lock_guard lock(stateMutex_);
    failure_ = error.empty() ? std::string("unknown write error") : error;
}

// ---- Environment ---------------------------------------------------------------

Environment platformEnvironment() {
    Environment environment{};
    environment.enumerate = [](std::string& error) {
        return platform::enumerateHidDevices(error);
    };
    environment.openTransport = [](const HidDeviceInfo& info, std::string& error) {
        TransportPtr transport(platform::createHidTransport(info, error));
        if (!transport || !transport->isOpen()) return TransportPtr{};
        return transport;
    };
    environment.openInput = [](const HidDeviceInfo& vendorInterface,
                               std::optional<unsigned int> xinputIndex, std::string& error) {
        return platform::openXInputPhysicalInputSource(
            vendorInterface.vendorId, vendorInterface.productId, xinputIndex, error);
    };
    return environment;
}

// ---- Controller ----------------------------------------------------------------

BetopController::MotorStopGuard::~MotorStopGuard() {
    if (!link_) return;
    link_->stop();  // no queued frame may overtake the stop
    std::string ignored;
    (void)link_->sendTriggerClear(ignored);  // triggers first: a stop always ends with the motors at zero
    (void)link_->sendStop(ignored);
}

BetopController::BetopController(TransportPtr transport, const ModelInfo& model,
                                 Environment environment)
    : link_(std::move(transport), model, environment.timing),
      environment_(std::move(environment)) {}

BetopController::~BetopController() {
    // The writer reads the translator; stop it before any member goes away.
    link_.stop();
}

std::unique_ptr<BetopController> BetopController::open(TransportPtr transport,
                                                       const std::function<bool()>& shouldStop,
                                                       std::string& error,
                                                       bool& identityUnanswered,
                                                       Environment environment) {
    identityUnanswered = false;
    if (!transport || !transport->isOpen()) {
        error = "The Betop vendor interface is not open";
        return nullptr;
    }
    const auto& info = transport->info();
    if (info.vendorId == kBootloaderVendorId) {
        error = "Refusing VID 0x20DD: this Betop device is in its firmware-update bootloader";
        return nullptr;
    }
    if (!isVendorInterface(info)) {
        error = "Refusing " + hex(info.vendorId, 4) + ":" + hex(info.productId, 4) +
                " usage page " + hex(info.usagePage, 4) + " usage " + hex(info.usage, 4) +
                ": not a Betop KP70 vendor interface (0x20BC, usage page 0x00FF, usage 0x0003)";
        return nullptr;
    }
    if (info.inputReportLength == 0) {
        error = "The Betop vendor interface declares no input report for identity replies";
        return nullptr;
    }
    if (info.outputReportLength != 0 && info.outputReportLength < kDefaultFrameLength) {
        error = "The Betop vendor interface declares " + std::to_string(info.outputReportLength) +
                "-byte output reports; the protocol needs 64";
        return nullptr;
    }
    const auto* model = findModel(info.vendorId, info.productId);
    std::unique_ptr<BetopController> controller(
        new BetopController(std::move(transport), *model, std::move(environment)));
    const auto baseInfo = requestBaseInfo(controller->link_, shouldStop, error, identityUnanswered);
    if (!baseInfo) return nullptr;
    controller->identityBaseInfo_ = *baseInfo;
    controller->firmware_ = requestFirmwareInfo(controller->link_, shouldStop);
    return controller;
}

devices::ControllerCaps BetopController::caps() const noexcept {
    devices::ControllerCaps caps{};
    caps.pcmHaptics = false;
    caps.reattach = true;
    return caps;
}

std::string BetopController::describe() const {
    return "Betop " + shortModelName(link_.model()) + " (" + connectionName() + ")";
}

std::string BetopController::connectionName() const {
    return link_.model().isDongle ? "dongle" : "wired";
}

std::string BetopController::selectionSummary() const {
    return "Betop " + shortModelName(link_.model()) + " over " +
           (link_.model().isDongle ? "2.4 GHz dongle" : "USB cable");
}

std::optional<devices::BatteryState> BetopController::battery() const {
    const auto info = link_.latestBaseInfo().value_or(identityBaseInfo_);
    const auto percent = batteryPercent(info);
    return devices::BatteryState{
        percent, dualsense::toChargeState(charging(info), !link_.model().isDongle, percent)};
}

void BetopController::writeIdentity(std::ostream& out) const {
    const auto& model = link_.model();
    const auto info = link_.latestBaseInfo().value_or(identityBaseInfo_);
    out << "Verified: " << describe() << '\n'
        << "Model: " << model.modelId << ", " << model.retailName << '\n'
        << "Connection: " << connectionName() << " (PID " << hex(model.pid, 4) << ")\n"
        << "Battery level: " << static_cast<unsigned>(batteryPercent(info)) << '%'
        << (charging(info) ? " (charging)" : "") << '\n';
    if (firmware_) {
        out << "Firmware: " << static_cast<unsigned>(firmware_->fwVer) << '.'
            << static_cast<unsigned>(firmware_->minorFwVer) << '.'
            << static_cast<unsigned>(firmware_->locFwVer) << '\n';
    } else {
        out << "Firmware: not reported\n";
    }
    out << (link_.supportsResistance()
                ? "Adaptive triggers: yes (motorized resistance)\n"
                : "Adaptive triggers: no (trigger vibration motors only)\n")
        << "Realtime voice-coil haptics: no\n";
}

std::unique_ptr<platform::PhysicalInputSource> BetopController::openInput(
    std::optional<unsigned int> xinputIndex, std::string& error) {
    if (!environment_.openInput) {
        error = "No input source is available for Betop controllers";
        return nullptr;
    }
    xinputIndex_ = xinputIndex;
    std::string cause;
    auto input = environment_.openInput(link_.info(), xinputIndex, cause);
    if (!input) {
        error = "Betop XInput input unavailable (the pad must be in PC/XInput mode): " + cause;
        return nullptr;
    }
    const auto level = battery().value_or(devices::BatteryState{});
    return std::make_unique<BatteryOverridingInput>(std::move(input), level);
}

void BetopController::beginRuntime(Clock::time_point now) {
    (void)now;
    batteryGenerationSeen_ = 0;
}

void BetopController::tick(Clock::time_point now, platform::PhysicalInputSource& input,
                           std::ostream& warnings) {
    (void)now;
    (void)warnings;
    const auto generation = link_.baseInfoGeneration();
    if (generation == batteryGenerationSeen_) return;
    batteryGenerationSeen_ = generation;
    if (const auto state = battery()) input.setBatteryState(state->percent, state->chargeState);
}

devices::BatteryTelemetry BetopController::batteryTelemetry() const {
    const auto stats = link_.stats();
    devices::BatteryTelemetry telemetry{};
    telemetry.source = "betop";
    telemetry.refreshes = stats.baseInfoReplies;
    telemetry.failures =
        stats.batteryPolls > stats.baseInfoReplies ? stats.batteryPolls - stats.baseInfoReplies : 0;
    return telemetry;
}

bool BetopController::reacquire(const HidDeviceInfo& lostInterface, bool singleControllerSession,
                                const std::function<bool()>& shouldStop, std::string& error) {
    std::string findError;
    const auto candidates = environment_.enumerate
        ? selectCandidates(environment_.enumerate(findError))
        : std::vector<HidDeviceInfo>{};

    std::vector<std::size_t> attempts;
    if (const auto same = cli::selectReturningController(lostInterface, candidates,
                                                         singleControllerSession)) {
        attempts.push_back(*same);
    }
    // Cable and dongle have different PIDs, and the dongle can stay visible after the pad
    // moved to the cable. So the other connection is tried even when the old one is there.
    const auto* lostModel = findModel(lostInterface.vendorId, lostInterface.productId);
    if (singleControllerSession && lostModel) {
        std::vector<std::size_t> otherConnection;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            const auto* model = findModel(candidates[i].vendorId, candidates[i].productId);
            if (model->modelId == lostModel->modelId && model->isDongle != lostModel->isDongle) {
                otherConnection.push_back(i);
            }
        }
        if (otherConnection.size() == 1) attempts.push_back(otherConnection.front());
    }
    if (attempts.empty()) {
        error = findError.empty() ? "the controller is not visible yet" : findError;
        return false;
    }
    for (const auto index : attempts) {
        error.clear();
        if (reacquireOn(candidates[index], shouldStop, error)) return true;
        if (cancelled(shouldStop)) return false;
    }
    return false;
}

bool BetopController::reacquireOn(const HidDeviceInfo& info,
                                  const std::function<bool()>& shouldStop, std::string& error) {
    auto transport = environment_.openTransport ? environment_.openTransport(info, error)
                                                : TransportPtr{};
    if (!transport || !transport->isOpen()) {
        if (error.empty()) error = "could not open the Betop vendor interface";
        return false;
    }
    BetopLink returned(std::move(transport), *findModel(info.vendorId, info.productId),
                       environment_.timing);
    bool unanswered = false;
    const auto baseInfo = requestBaseInfo(returned, shouldStop, error, unanswered);
    if (!baseInfo) return false;
    // The pad can answer before Windows has its XInput side ready. Isolation needs that side
    // to be there, so wait for it here.
    std::string cause;
    if (!environment_.openInput || !environment_.openInput(info, xinputIndex_, cause)) {
        error = "the controller is not sending input yet: " + cause;
        return false;
    }
    link_.adopt(returned);
    identityBaseInfo_ = *baseInfo;
    return true;
}

void BetopController::releaseTransport() noexcept {
    link_.close();
}

std::optional<devices::BaselineFailure> BetopController::establishFeedbackBaseline(
    bool routeRumble) {
    routeRumble_ = routeRumble;
    std::string error;
    if (!link_.sendVibrate(MotorFrame{}, error)) {
        return devices::BaselineFailure{devices::BaselineStep::Rumble, std::move(error)};
    }
    if (!link_.sendTriggerClear(error)) {
        return devices::BaselineFailure{devices::BaselineStep::Triggers, std::move(error)};
    }
    if (stopGuard_) stopGuard_->dismiss();
    stopGuard_ = std::make_unique<MotorStopGuard>(link_);
    return std::nullopt;
}

std::optional<devices::BaselineFailure> BetopController::restoreFeedbackBaseline() {
    std::string error;
    if (!link_.sendVibrate(MotorFrame{}, error)) {
        return devices::BaselineFailure{devices::BaselineStep::Rumble, std::move(error)};
    }
    if (!link_.sendTriggerClear(error)) {
        return devices::BaselineFailure{devices::BaselineStep::Triggers, std::move(error)};
    }
    return std::nullopt;
}

void BetopController::createFeedback(const devices::FeedbackSettings& settings,
                                     const dualsense::DualSenseInputState& initial) {
    settings_ = settings;
    TranslatorSettings translatorSettings{};
    translatorSettings.triggerStrengthPercent = settings.triggerStrengthPercent;
    translatorSettings.vibrationStrengthPercent = settings.vibrationStrengthPercent;
    translatorSettings.hapticThresholdPercent = settings.hapticThresholdPercent;
    translatorSettings.routeRumble = settings.routeRumble;
    translatorSettings.triggerResistance = link_.supportsResistance();
    auto translator = std::make_unique<FeedbackTranslator>(translatorSettings);
    translator->onTriggerPositions(initial.l2, initial.r2);
    std::lock_guard lock(translatorMutex_);
    translator_ = std::move(translator);
    translating_ = true;
}

void BetopController::releaseFeedback() noexcept {
    {
        std::lock_guard lock(translatorMutex_);
        translating_ = false;
        translator_.reset();
        triggerOverride_.reset();
    }
    link_.stop();
    writeFailure_.clear();
}

void BetopController::handleFeedback(const dualsense::DualSenseFeedback& feedback) {
    std::lock_guard lock(translatorMutex_);
    if (translating_ && translator_) translator_->onFeedback(feedback, Clock::now());
}

void BetopController::updateTriggerPositions(std::uint8_t left, std::uint8_t right) {
    std::lock_guard lock(translatorMutex_);
    if (translator_) translator_->onTriggerPositions(left, right);
}

bool BetopController::setTriggerMotorOverride(std::optional<devices::TriggerMotorLevels> levels) {
    // The KP70C ignores the 0x16 trigger-motor bytes (hardware, 2026-12-19); its triggers are 0x56 only.
    if (link_.supportsResistance()) return !levels.has_value();
    std::lock_guard lock(translatorMutex_);
    triggerOverride_ = levels;
    return true;
}

MotorFrame BetopController::nextFrame(Clock::time_point now) {
    std::lock_guard lock(translatorMutex_);
    if (!translating_ || !translator_) return MotorFrame{};
    auto frame = translator_->tick(now);
    if (triggerOverride_) {
        frame.triggerLeft = triggerOverride_->left;
        frame.triggerRight = triggerOverride_->right;
    }
    return frame;
}

ResistancePair BetopController::nextResistance(Clock::time_point now) {
    std::lock_guard lock(translatorMutex_);
    if (!translating_ || !translator_) return {};
    return translator_->resistance(now);
}

bool BetopController::startWriter(std::string& cause) {
    const auto frames = [this](Clock::time_point now) { return nextFrame(now); };
    return link_.supportsResistance()
        ? link_.start(frames, [this](Clock::time_point now) { return nextResistance(now); }, cause)
        : link_.start(frames, cause);
}

bool BetopController::resumeFeedbackWriter(std::string& error) {
    return startWriter(error);
}

bool BetopController::startFeedback(std::string& error) {
    std::string cause;
    if (!startWriter(cause)) {
        error = "Could not start the Betop feedback writer: " + cause;
        return false;
    }
    return true;
}

bool BetopController::feedbackFailed() {
    if (!writeFailure_.empty()) return true;
    if (auto failure = link_.failure()) {
        writeFailure_ = std::move(*failure);
        return true;
    }
    return false;
}

std::optional<devices::ControllerFailure> BetopController::feedbackFailure() const {
    if (writeFailure_.empty()) return std::nullopt;
    return devices::ControllerFailure{
        4, "Bridge stopped after repeated Betop feedback write failures: " + writeFailure_};
}

void BetopController::quiesceFeedback() noexcept {
    {
        std::lock_guard lock(translatorMutex_);
        translating_ = false;
        if (translator_) translator_->reset();
    }
    link_.stop();  // no queued frame may overtake the stop below
    std::string ignored;
    (void)clearTriggers(ignored);  // triggers first: a stop always ends with the motors at zero
    (void)stopMotors(ignored);
}

bool BetopController::stopMotors(std::string& error) {
    return link_.sendStop(error);
}

bool BetopController::clearTriggers(std::string& error) {
    return link_.sendTriggerClear(error);
}

bool BetopController::resetRumble(std::string& error) {
    // A pad that is away has nothing left to stop: its effects ended with the connection.
    const bool ok = !link_.isOpen() || stopMotors(error);
    if (ok && stopGuard_ && !link_.running()) stopGuard_->dismiss();
    return ok;
}

bool BetopController::resetTriggers(bool controllerAbsent, std::string& error) {
    if (controllerAbsent) {
        if (stopGuard_) stopGuard_->dismiss();
        return true;
    }
    std::string cause;
    const bool ok = clearTriggers(cause) && stopMotors(cause);
    if (!ok) {
        error = "Betop motor stop failed: " + cause;
        return false;
    }
    if (stopGuard_ && !link_.running()) stopGuard_->dismiss();
    return true;
}

std::string BetopController::feedbackRoutingSummary() const {
    std::string summary = link_.supportsResistance()
        ? "Betop trigger-resistance routing enabled (live 0x56 effects).\n"
        : "Betop trigger-motor routing enabled.\n";
    summary += settings_.routeRumble
        ? "Grip-motor rumble and DualSense audio-haptics routing enabled.\n"
        : "Grip-rumble and audio haptics routing remain disabled.\n";
    return summary;
}

std::string_view BetopController::routingName() const {
    return "trigger-and-grip-motors";
}

bool BetopController::rumbleRouted() const {
    return settings_.routeRumble;
}

bool BetopController::usesHapticThreshold() const {
    return settings_.routeRumble;
}

std::string_view BetopController::stoppedMessage() const {
    return "Betop trigger and grip motors stopped.\n";
}

void BetopController::writeSummary(std::ostream& out, devices::SummarySection section) const {
    const auto stats = link_.stats();
    switch (section) {
    case devices::SummarySection::Triggers:
        if (link_.supportsResistance()) {
            out << "betop_trigger_effect_writes=" << stats.triggerEffectWrites << '\n'
                << "betop_last_trigger_effect=" << static_cast<unsigned>(stats.lastResistance.left.type) << ','
                << static_cast<unsigned>(stats.lastResistance.right.type) << '\n';
        }
        break;
    case devices::SummarySection::Rumble:
        out << "betop_vibrate_writes=" << stats.vibrateWrites << '\n'
            << "betop_frame_refreshes=" << stats.frameRefreshes << '\n'
            << "betop_last_frame=" << static_cast<unsigned>(stats.lastFrame.gripLeft) << ','
            << static_cast<unsigned>(stats.lastFrame.gripRight) << ','
            << static_cast<unsigned>(stats.lastFrame.triggerLeft) << ','
            << static_cast<unsigned>(stats.lastFrame.triggerRight) << '\n'
            << "audio_haptics_threshold_percent=" << settings_.hapticThresholdPercent << '\n';
        break;
    case devices::SummarySection::Controller:
        out << "betop_model=" << link_.model().modelId << '\n'
            << "betop_connection=" << connectionName() << '\n'
            << "betop_write_spacing_ms=" << link_.timing().writeSpacing.count() << '\n'
            << "betop_writes=" << stats.writes << '\n'
            << "betop_write_failures=" << stats.writeFailures << '\n'
            << "betop_write_max_us=" << stats.maximumWriteUs << '\n'
            << "betop_pings=" << stats.pings << '\n'
            << "betop_ping_replies=" << stats.pingReplies << '\n'
            << "betop_battery_polls=" << stats.batteryPolls << '\n'
            << "betop_base_info_replies=" << stats.baseInfoReplies << '\n'
            << "betop_read_failures=" << stats.readFailures << '\n';
        break;
    }
}

// ---- Family --------------------------------------------------------------------

devices::ControllerFamily controllerFamily(Environment environment) {
    auto shared = std::make_shared<const Environment>(std::move(environment));
    devices::ControllerFamily family{};
    family.name = kFamilyName;
    family.findCandidates = [shared](std::string& error) {
        if (!shared->enumerate) return std::vector<HidDeviceInfo>{};
        return selectCandidates(shared->enumerate(error));
    };
    family.open = [shared](const HidDeviceInfo& info, const std::function<bool()>& shouldStop,
                           std::string& error, bool& identityUnanswered)
        -> std::unique_ptr<devices::PhysicalController> {
        identityUnanswered = false;
        // Checked before opening: never open the bootloader or another collection.
        if (info.vendorId == kBootloaderVendorId || !isVendorInterface(info)) {
            error = "Refusing to open a HID interface that is not a Betop KP70 vendor collection";
            return nullptr;
        }
        if (!shared->openTransport) {
            error = "No HID transport is available";
            return nullptr;
        }
        auto transport = shared->openTransport(info, error);
        if (!transport) {
            if (error.empty()) error = "Could not open the Betop vendor interface";
            return nullptr;
        }
        return BetopController::open(std::move(transport), shouldStop, error, identityUnanswered,
                                     *shared);
    };
    return family;
}

devices::ControllerFamily controllerFamily() {
    return controllerFamily(platformEnvironment());
}

} // namespace asb::betop
