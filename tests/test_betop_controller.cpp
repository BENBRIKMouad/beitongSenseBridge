#ifdef NDEBUG
#undef NDEBUG
#endif

// BetopController and BetopLink against a fake HID transport. No real device,
// XInput slot or driver is touched: enumeration, transports and the input
// source all come from a test Environment.

#include "betop/BetopController.h"
#include "betop/BetopProtocol.h"
#include "cli/ControllerTestRunner.h"
#include "devices/ControllerSelection.h"
#include "dualsense/DualSenseInput.h"
#include "platform/PhysicalInputSource.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

// Same shapes as tests/test_betop_protocol.cpp, for the generated golden vectors.
struct GoldenModel {
    const char* name;
    const char* modelId;
    std::uint16_t padPid;
    std::uint16_t donglePid;
};
struct GoldenEncode {
    const char* name;
    std::vector<std::uint8_t> bytes;
    std::size_t frameLen;
    std::vector<const char*> models;
};
struct GoldenField {
    const char* key;
    long long value;
};
struct GoldenDecode {
    const char* name;
    std::vector<std::uint8_t> raw;
    std::vector<GoldenField> fields;
};

#include "generated/betop_golden.inc"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using asb::HidDeviceInfo;
using asb::betop::BetopController;
using asb::betop::BetopLink;
using asb::betop::Environment;
using asb::betop::MotorFrame;
using asb::betop::Timing;
using asb::betop::TransportPtr;

const std::vector<std::uint8_t>& golden(std::string_view name) {
    for (const auto& vector : kGoldenDecode) {
        if (name == vector.name) return vector.raw;
    }
    assert(false && "missing golden decode vector");
    static const std::vector<std::uint8_t> none;
    return none;
}

long long goldenField(std::string_view name, std::string_view key) {
    for (const auto& vector : kGoldenDecode) {
        if (name != vector.name) continue;
        for (const auto& field : vector.fields) {
            if (key == field.key) return field.value;
        }
    }
    assert(false && "missing golden field");
    return -1;
}

std::vector<std::uint8_t> goldenEncode(std::string_view name) {
    for (const auto& vector : kGoldenEncode) {
        if (name == vector.name) return vector.bytes;
    }
    assert(false && "missing golden encode vector");
    return {};
}

struct RecordedWrite {
    Clock::time_point at;
    std::vector<std::uint8_t> bytes;
};

// Shared between the test and the fake transport, so the test can inspect
// writes made while the controller destroys its transport.
struct Recorder {
    std::mutex mutex;
    std::condition_variable replyReady;
    std::vector<RecordedWrite> writes;
    std::deque<std::vector<std::uint8_t>> replies;
    std::vector<std::uint8_t> baseInfoReply = golden("base_info_reply");
    bool answerBaseInfo = true;
    bool answerPing = true;
    bool answerFirmware = true;
    bool failWrites = false;
    bool failReads = false;
    int transportsDestroyed = 0;

    std::vector<RecordedWrite> snapshot() {
        std::lock_guard lock(mutex);
        return writes;
    }
    std::size_t writeCount() {
        std::lock_guard lock(mutex);
        return writes.size();
    }
    void set(const std::function<void(Recorder&)>& change) {
        std::lock_guard lock(mutex);
        change(*this);
    }
};

class FakeTransport final : public asb::platform::HidTransport {
public:
    FakeTransport(HidDeviceInfo info, std::shared_ptr<Recorder> recorder)
        : info_(std::move(info)), recorder_(std::move(recorder)) {}
    ~FakeTransport() override {
        std::lock_guard lock(recorder_->mutex);
        ++recorder_->transportsDestroyed;
    }

    bool isOpen() const noexcept override { return true; }
    const HidDeviceInfo& info() const noexcept override { return info_; }

    bool writeOutputReport(std::span<const std::uint8_t> report, std::string& error) override {
        std::lock_guard lock(recorder_->mutex);
        recorder_->writes.push_back({Clock::now(), {report.begin(), report.end()}});
        if (recorder_->failWrites) {
            error = "fake write failure";
            return false;
        }
        if (report.size() >= 2) {
            if (report[1] == 0x15 && recorder_->answerBaseInfo) {
                recorder_->replies.push_back(recorder_->baseInfoReply);
            } else if (report[1] == 0x21 && recorder_->answerPing) {
                recorder_->replies.push_back(golden("ping_reply"));
            } else if (report[1] == 0x55 && recorder_->answerFirmware) {
                recorder_->replies.push_back(golden("fw_info_reply"));
            }
        }
        recorder_->replyReady.notify_all();
        return true;
    }

    asb::platform::HidReadStatus readInputReport(std::span<std::uint8_t> report,
                                                 std::chrono::milliseconds timeout,
                                                 std::size_t& bytesRead,
                                                 std::string& error) override {
        bytesRead = 0;
        std::unique_lock lock(recorder_->mutex);
        if (recorder_->failReads) {
            error = "fake read failure";
            return asb::platform::HidReadStatus::Error;
        }
        // Blocks for the timeout like a real overlapped read.
        if (!recorder_->replyReady.wait_for(lock, timeout,
                                            [&] { return !recorder_->replies.empty(); })) {
            return asb::platform::HidReadStatus::Timeout;
        }
        const auto reply = recorder_->replies.front();
        recorder_->replies.pop_front();
        bytesRead = std::min(report.size(), reply.size());
        std::copy_n(reply.begin(), bytesRead, report.begin());
        return asb::platform::HidReadStatus::Data;
    }

private:
    HidDeviceInfo info_;
    std::shared_ptr<Recorder> recorder_;
};

class FakeInputSource final : public asb::platform::PhysicalInputSource {
public:
    // Behaves like the XInput source on a wired pad: always "100 %, full".
    asb::platform::PhysicalInputStatus waitForState(asb::dualsense::DualSenseInputState& state,
                                                    std::chrono::milliseconds,
                                                    std::string&) override {
        state.batteryPercent = 100;
        state.chargeState = asb::dualsense::chargeStatus::kFull;
        state.l2 = 42;
        return asb::platform::PhysicalInputStatus::State;
    }
    std::string_view backendName() const noexcept override { return "fake-xinput"; }
    bool eventDriven() const noexcept override { return false; }
    asb::platform::PhysicalInputSourceStats stats() const noexcept override { return {}; }
    void setBatteryState(std::uint8_t percent, std::uint8_t chargeState) noexcept override {
        battery = percent;
        charge = chargeState;
        ++batteryUpdates;
    }

    std::optional<std::uint8_t> battery;
    std::uint8_t charge = 0;
    int batteryUpdates = 0;
};

HidDeviceInfo interfaceInfo(std::uint16_t vid, std::uint16_t pid, std::uint16_t usagePage,
                            std::uint16_t usage, std::wstring path) {
    HidDeviceInfo info{};
    info.path = std::move(path);
    info.vendorId = vid;
    info.productId = pid;
    info.usagePage = usagePage;
    info.usage = usage;
    info.inputReportLength = 64;
    info.outputReportLength = 64;
    return info;
}

HidDeviceInfo kp70cWired() {
    return interfaceInfo(0x20BC, 0x5173, 0x00FF, 0x0003, L"betop-kp70c-vendor");
}

// The older KP70 family keeps the trigger-motor rendering (no 0x56).
HidDeviceInfo kp70Wired() {
    return interfaceInfo(0x20BC, 0x512F, 0x00FF, 0x0003, L"betop-kp70-vendor");
}

TransportPtr fakeTransport(HidDeviceInfo info, std::shared_ptr<Recorder> recorder) {
    return TransportPtr(new FakeTransport(std::move(info), std::move(recorder)));
}

Timing fastTiming() {
    Timing timing{};
    timing.identityTimeout = 60ms;
    timing.identityAttempts = 2;
    timing.firmwareInfoTimeout = 60ms;
    return timing;
}

struct OpenedInput {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    std::optional<unsigned int> index;
    int calls = 0;
};

Environment testEnvironment(std::shared_ptr<Recorder> recorder, Timing timing,
                            std::shared_ptr<OpenedInput> opened = {},
                            std::vector<HidDeviceInfo> enumerated = {},
                            std::shared_ptr<std::vector<HidDeviceInfo>> transportsOpened = {}) {
    Environment environment{};
    environment.timing = timing;
    environment.enumerate = [enumerated](std::string&) { return enumerated; };
    environment.openTransport = [recorder, transportsOpened](const HidDeviceInfo& info,
                                                             std::string&) {
        if (transportsOpened) transportsOpened->push_back(info);
        return fakeTransport(info, recorder);
    };
    environment.openInput = [opened](const HidDeviceInfo& info, std::optional<unsigned int> index,
                                     std::string&)
        -> std::unique_ptr<asb::platform::PhysicalInputSource> {
        if (opened) {
            opened->vid = info.vendorId;
            opened->pid = info.productId;
            opened->index = index;
            ++opened->calls;
        }
        return std::make_unique<FakeInputSource>();
    };
    return environment;
}

std::unique_ptr<BetopController> openController(const std::shared_ptr<Recorder>& recorder,
                                                Timing timing = fastTiming(),
                                                std::shared_ptr<OpenedInput> opened = {},
                                                HidDeviceInfo info = kp70cWired()) {
    std::string error;
    bool unanswered = false;
    auto controller = BetopController::open(fakeTransport(std::move(info), recorder), {}, error,
                                            unanswered, testEnvironment(recorder, timing, opened));
    if (!controller) std::cerr << "open failed: " << error << '\n';
    assert(controller);
    assert(!unanswered);
    return controller;
}

bool isZeroVibrate(const RecordedWrite& write) {
    return write.bytes.size() == 64 && write.bytes[1] == 0x16 &&
           std::all_of(write.bytes.begin() + 2, write.bytes.end(),
                       [](std::uint8_t b) { return b == 0; });
}

std::size_t countCommand(const std::vector<RecordedWrite>& writes, std::uint8_t command) {
    return static_cast<std::size_t>(std::count_if(
        writes.begin(), writes.end(),
        [command](const RecordedWrite& w) { return w.bytes.size() > 1 && w.bytes[1] == command; }));
}

// Every byte that reached the transport: 64-byte frames, report ID 0x02, a
// command the bridge path may send, no forbidden opcode, zero padding.
struct TriggerWrite {
    std::uint8_t side = 0;
    asb::betop::ResistanceEffect effect;
};

// 0x56 writes, decoded back into effects (start/strength always; the rest by type).
std::vector<TriggerWrite> triggerWrites(const std::vector<RecordedWrite>& writes) {
    std::vector<TriggerWrite> out;
    for (const auto& write : writes) {
        if (write.bytes.size() < 10 || write.bytes[1] != 0x56) continue;
        TriggerWrite t;
        t.side = write.bytes[2];
        t.effect.type = static_cast<asb::betop::ResistanceType>(write.bytes[3]);
        t.effect.start = write.bytes[4];
        t.effect.strength = write.bytes[5];
        if (t.effect.type == asb::betop::ResistanceType::Gun) {
            t.effect.startStrength = write.bytes[6];
            t.effect.frequency = write.bytes[7];
        } else if (t.effect.type == asb::betop::ResistanceType::Shot) {
            t.effect.range = write.bytes[6];
        }
        out.push_back(t);
    }
    return out;
}

bool isValidTriggerEffectWrite(const RecordedWrite& write) {
    const auto decoded = triggerWrites({write});
    if (decoded.size() != 1 || decoded[0].side > 1) return false;
    // Re-encoding gives the very same frame: nothing outside the typed encoder reached the pad.
    const auto again = asb::betop::setTriggerEffect(static_cast<asb::betop::ResistanceSide>(decoded[0].side),
                                                    decoded[0].effect);
    return again && std::equal(again->frame().begin(), again->frame().end(), write.bytes.begin(), write.bytes.end());
}

void assertOnlyAllowListedWrites(const std::vector<RecordedWrite>& writes) {
    for (const auto& write : writes) {
        assert(write.bytes.size() == kGoldenFrameLen);
        assert(write.bytes[0] == kGoldenReportId);
        const auto command = write.bytes[1];
        assert(asb::betop::isAllowed(command));
        assert(std::find(kGoldenForbidden.begin(), kGoldenForbidden.end(), command) ==
               kGoldenForbidden.end());
        // The bridge never sends setFuncReset (0x36) or exitMode (0x31).
        assert(command == 0x15 || command == 0x16 || command == 0x21 || command == 0x55 || command == 0x56);
        const std::size_t meaningful = command == 0x16 ? 6 : command == 0x21 ? 4 : command == 0x56 ? 10 : 2;
        if (command == 0x56) assert(isValidTriggerEffectWrite(write));
        assert(std::all_of(write.bytes.begin() + static_cast<std::ptrdiff_t>(meaningful),
                           write.bytes.end(), [](std::uint8_t b) { return b == 0; }));
        if (command == 0x21) {
            const auto expected = goldenEncode("ping");
            assert(std::equal(expected.begin(), expected.end(), write.bytes.begin()));
        }
    }
}

void assertPaced(const std::vector<RecordedWrite>& writes) {
    for (std::size_t i = 1; i < writes.size(); ++i) {
        assert(writes[i].at - writes[i - 1].at >= 16ms);
    }
}

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

// ---- Enumeration and identity ------------------------------------------------

void modelTableMatchesGolden() {
    assert(kGoldenVid == asb::betop::kVendorId);
    for (const auto& model : kGoldenModels) {
        for (const auto pid : {model.padPid, model.donglePid}) {
            const auto info = interfaceInfo(kGoldenVid, pid, 0x00FF, 0x0003, L"golden");
            assert(asb::betop::isVendorInterface(info));
        }
    }
}

void enumerationKeepsOnlyVendorCollections() {
    auto recorder = std::make_shared<Recorder>();
    const std::vector<HidDeviceInfo> enumerated{
        interfaceInfo(0x20BC, 0x5173, 0x0001, 0x0005, L"kp70c-gamepad-collection"),
        kp70cWired(),
        interfaceInfo(0x20DD, 0x5174, 0x00FF, 0x0003, L"kp70c-bootloader"),
        interfaceInfo(0x20BC, 0x5173, 0x00FF, 0x0001, L"kp70c-other-vendor-usage"),
        interfaceInfo(0x20BC, 0x5173, 0xFF00, 0x0003, L"kp70c-wrong-usage-page"),
        interfaceInfo(0x20BC, 0x1234, 0x00FF, 0x0003, L"betop-unknown-pid"),
        interfaceInfo(0x37D7, 0x2401, 0xFFA0, 0x0001, L"flydigi"),
        interfaceInfo(0x20BC, 0x5130, 0x00FF, 0x0003, L"kp70-dongle-vendor"),
    };
    auto opened = std::make_shared<std::vector<HidDeviceInfo>>();
    const auto family = asb::betop::controllerFamily(
        testEnvironment(recorder, fastTiming(), {}, enumerated, opened));
    assert(family.name == "betop");

    std::string error;
    const auto candidates = family.findCandidates(error);
    assert(error.empty());
    assert(candidates.size() == 2);
    assert(candidates[0].path == L"betop-kp70c-vendor");
    assert(candidates[0].product == L"Betop KP70C (wired)");
    assert(candidates[1].path == L"kp70-dongle-vendor");
    assert(candidates[1].product == L"Betop KP70 (2.4 GHz dongle)");

    // Even if asked directly, the family opens only vendor collections.
    for (const auto& info : enumerated) {
        std::string openError;
        bool unanswered = false;
        auto controller = family.open(info, {}, openError, unanswered);
        assert(static_cast<bool>(controller) == asb::betop::isVendorInterface(info));
        assert(!unanswered);
    }
    assert(opened->size() == 2);
    for (const auto& info : *opened) {
        assert(info.vendorId == 0x20BC);
        assert(info.usagePage == 0x00FF && info.usage == 0x0003);
    }
    assertOnlyAllowListedWrites(recorder->snapshot());
}

void identityAcceptsBaseInfoReply() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);

    const auto writes = recorder->snapshot();
    assert(writes.size() == 2);
    assert(writes[0].bytes[1] == 0x15);
    assert(writes[1].bytes[1] == 0x55);
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);

    assert(controller->familyName() == "betop");
    assert(controller->describe() == "Betop KP70C (wired)");
    assert(controller->connectionName() == "wired");
    assert(controller->selectionSummary() == "Betop KP70C over USB cable");
    const auto caps = controller->caps();
    assert(!caps.pcmHaptics && caps.reattach);
    assert(controller->calibrationModel().empty());

    // Battery decoded from the golden 0x15 reply (75 %, charging).
    const auto battery = controller->battery();
    assert(battery);
    const auto percent = static_cast<std::uint8_t>(goldenField("base_info_reply", "bat_level"));
    assert(battery->percent == percent);
    assert(battery->chargeState == asb::dualsense::toChargeState(true, true, percent));

    assert(controller->firmware());
    assert(controller->firmware()->fwVer == goldenField("fw_info_reply", "fwver"));

    std::ostringstream identity;
    controller->writeIdentity(identity);
    const auto text = identity.str();
    assert(text.rfind("Verified: Betop KP70C (wired)\n", 0) == 0);
    assert(text.find("Battery level: 75% (charging)") != std::string::npos);
    assert(text.find("Firmware: 1.2.1") != std::string::npos);
    // The KP70C family drives trigger resistance (0x56).
    assert(text.find("Adaptive triggers: yes (motorized resistance)") != std::string::npos);

    // Identify never establishes a baseline, so destroying sends nothing more.
    controller.reset();
    assert(recorder->writeCount() == 2);
    assert(recorder->transportsDestroyed == 1);
}

void identitySilentPadIsUnanswered() {
    auto recorder = std::make_shared<Recorder>();
    recorder->answerBaseInfo = false;
    std::string error;
    bool unanswered = false;
    const auto start = Clock::now();
    auto controller = BetopController::open(fakeTransport(kp70cWired(), recorder), {}, error,
                                            unanswered, testEnvironment(recorder, fastTiming()));
    const auto elapsed = Clock::now() - start;
    assert(!controller);
    assert(unanswered);
    assert(error.find("No Betop base-info (0x15) reply") != std::string::npos);
    // Two attempts with a 60 ms timeout each: bounded, not a busy loop.
    assert(elapsed >= 100ms && elapsed < 2s);
    const auto writes = recorder->snapshot();
    assert(writes.size() == 2 && countCommand(writes, 0x15) == 2);
    assertOnlyAllowListedWrites(writes);

    // Through the seam: the selection reports IdentityUnanswered.
    const asb::devices::ControllerFamily families[] = {asb::betop::controllerFamily(
        testEnvironment(recorder, fastTiming(), {}, {kp70cWired()}))};
    auto failure = asb::devices::ControllerOpenFailure::Other;
    std::string seamError;
    assert(!asb::devices::openControllerAt(families, std::nullopt, {}, seamError, failure));
    assert(failure == asb::devices::ControllerOpenFailure::IdentityUnanswered);
}

void identityRejectsWrongInterfacesAndErrors() {
    // Bootloader and non-vendor collections are refused before any write.
    for (const auto& info :
         {interfaceInfo(0x20DD, 0x5174, 0x00FF, 0x0003, L"bootloader"),
          interfaceInfo(0x20BC, 0x5173, 0x0001, 0x0005, L"gamepad-collection"),
          interfaceInfo(0x054C, 0x0CE6, 0x00FF, 0x0003, L"not-betop")}) {
        auto recorder = std::make_shared<Recorder>();
        std::string error;
        bool unanswered = true;
        auto controller = BetopController::open(fakeTransport(info, recorder), {}, error,
                                                unanswered, testEnvironment(recorder, fastTiming()));
        assert(!controller);
        assert(!unanswered);
        assert(!error.empty());
        assert(recorder->writeCount() == 0);
    }

    // A read error is a failure, not silence.
    {
        auto recorder = std::make_shared<Recorder>();
        recorder->failReads = true;
        std::string error;
        bool unanswered = true;
        auto controller = BetopController::open(fakeTransport(kp70cWired(), recorder), {}, error,
                                                unanswered, testEnvironment(recorder, fastTiming()));
        assert(!controller && !unanswered && !error.empty());
    }

    // A write error is a failure too.
    {
        auto recorder = std::make_shared<Recorder>();
        recorder->failWrites = true;
        std::string error;
        bool unanswered = true;
        auto controller = BetopController::open(fakeTransport(kp70cWired(), recorder), {}, error,
                                                unanswered, testEnvironment(recorder, fastTiming()));
        assert(!controller && !unanswered);
        assert(error.find("0x15") != std::string::npos);
    }

    // Replies that do not decode as base info are never accepted.
    {
        auto recorder = std::make_shared<Recorder>();
        recorder->baseInfoReply = {0x02, 0x15, 0x4B};  // too short
        std::string error;
        bool unanswered = false;
        auto controller = BetopController::open(fakeTransport(kp70cWired(), recorder), {}, error,
                                                unanswered, testEnvironment(recorder, fastTiming()));
        assert(!controller && unanswered);
    }
}

// ---- Writer: pacing, latest value, keepalive, refresh -----------------------

struct SharedFrame {
    std::mutex mutex;
    MotorFrame frame{};
    void set(MotorFrame value) {
        std::lock_guard lock(mutex);
        frame = value;
    }
    MotorFrame get() {
        std::lock_guard lock(mutex);
        return frame;
    }
};

std::unique_ptr<BetopLink> makeLink(const std::shared_ptr<Recorder>& recorder, Timing timing) {
    static const auto* model = asb::betop::findModel(0x5173);
    return std::make_unique<BetopLink>(fakeTransport(kp70cWired(), recorder), *model, timing);
}

void writerPacesAndKeepsOnlyTheNewestFrame() {
    auto recorder = std::make_shared<Recorder>();
    auto link = makeLink(recorder, Timing{});
    auto shared = std::make_shared<SharedFrame>();
    std::string error;
    assert(link->start([shared](Clock::time_point) { return shared->get(); }, error));

    // A burst far faster than the pad may be written.
    const auto burstStart = Clock::now();
    std::uint64_t updates = 0;
    while (Clock::now() - burstStart < 150ms) {
        const auto value = static_cast<std::uint8_t>(1 + updates % 250);
        shared->set(MotorFrame{value, value, value, value});
        ++updates;  // no sleep: each time slice produces thousands of updates
    }
    const MotorFrame last{200, 201, 202, 203};
    shared->set(last);
    std::this_thread::sleep_for(100ms);
    const auto elapsed = Clock::now() - burstStart;
    link->stop();

    const auto writes = recorder->snapshot();
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);
    const auto vibrates = countCommand(writes, 0x16);
    const auto maximumWrites = static_cast<std::size_t>(elapsed / 16ms) + 2;
    assert(writes.size() <= maximumWrites);
    assert(vibrates >= 3);
    assert(updates > vibrates * 4);  // most intermediate values were never written
    // The newest value went out last.
    const auto lastVibrate = std::find_if(writes.rbegin(), writes.rend(),
                                          [](const RecordedWrite& w) { return w.bytes[1] == 0x16; });
    assert(lastVibrate != writes.rend());
    assert(lastVibrate->bytes[2] == 200 && lastVibrate->bytes[3] == 201 &&
           lastVibrate->bytes[4] == 202 && lastVibrate->bytes[5] == 203);
    assert(link->stats().lastFrame == last);
}

void keepaliveFollowsItsCadence() {
    auto recorder = std::make_shared<Recorder>();
    Timing timing{};
    timing.keepaliveInterval = 100ms;
    auto link = makeLink(recorder, timing);
    std::string error;
    const auto started = Clock::now();
    assert(link->start([](Clock::time_point) { return MotorFrame{}; }, error));
    std::this_thread::sleep_for(560ms);
    link->stop();

    const auto writes = recorder->snapshot();
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);
    std::vector<Clock::time_point> pings;
    for (const auto& write : writes) {
        if (write.bytes[1] == 0x21) pings.push_back(write.at);
    }
    // Zero frames are never sent or refreshed; only pings go out.
    assert(countCommand(writes, 0x16) == 0);
    assert(pings.size() >= 5 && pings.size() <= 6);
    assert(pings.front() - started < 50ms);
    for (std::size_t i = 1; i < pings.size(); ++i) {
        const auto gap = pings[i] - pings[i - 1];
        assert(gap >= 100ms && gap < 200ms);
    }
    assert(link->stats().pingReplies >= 4);  // replies were drained and decoded
}

void keepaliveIsNotStarvedByABusyEffect() {
    auto recorder = std::make_shared<Recorder>();
    Timing timing{};
    timing.keepaliveInterval = 100ms;
    auto link = makeLink(recorder, timing);
    std::atomic<std::uint8_t> phase{0};
    std::string error;
    // A frame that changes every period.
    assert(link->start(
        [&phase](Clock::time_point) {
            const auto value = static_cast<std::uint8_t>(1 + phase.fetch_add(1) % 200);
            return MotorFrame{value, 0, 0, value};
        },
        error));
    std::this_thread::sleep_for(450ms);
    link->stop();
    const auto writes = recorder->snapshot();
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);
    assert(countCommand(writes, 0x21) >= 4);
    assert(countCommand(writes, 0x16) >= 15);
}

void nonZeroFrameIsRefreshed() {
    auto recorder = std::make_shared<Recorder>();
    Timing timing{};
    timing.keepaliveInterval = 10s;
    timing.frameRefreshInterval = 120ms;
    auto link = makeLink(recorder, timing);
    std::string error;
    const MotorFrame held{10, 20, 30, 40};
    assert(link->start([held](Clock::time_point) { return held; }, error));
    std::this_thread::sleep_for(430ms);
    link->stop();

    const auto writes = recorder->snapshot();
    assertOnlyAllowListedWrites(writes);
    std::vector<Clock::time_point> vibrates;
    for (const auto& write : writes) {
        if (write.bytes[1] != 0x16) continue;
        assert(write.bytes[2] == 10 && write.bytes[3] == 20 && write.bytes[4] == 30 &&
               write.bytes[5] == 40);
        vibrates.push_back(write.at);
    }
    // First send, then a refresh about every 120 ms.
    assert(vibrates.size() >= 3 && vibrates.size() <= 5);
    for (std::size_t i = 1; i < vibrates.size(); ++i) {
        const auto gap = vibrates[i] - vibrates[i - 1];
        assert(gap >= 120ms && gap < 220ms);
    }
    assert(link->stats().frameRefreshes == vibrates.size() - 1);
}

void repeatedWriteFailuresLatch() {
    auto recorder = std::make_shared<Recorder>();
    Timing timing = fastTiming();
    timing.keepaliveInterval = 40ms;  // pings are the only writes while frames stay at zero
    auto controller = openController(recorder, timing);
    assert(!controller->establishFeedbackBaseline(true));
    controller->createFeedback(asb::devices::FeedbackSettings{}, {});
    std::string error;
    assert(controller->startFeedback(error));
    assert(!controller->feedbackFailed());
    recorder->set([](Recorder& r) { r.failWrites = true; });
    assert(waitFor([&] { return controller->feedbackFailed(); }, 2s));
    const auto failure = controller->feedbackFailure();
    assert(failure && failure->exitCode == 4);
    assert(failure->message.find("fake write failure") != std::string::npos);
    assert(!controller->link().running());
}

// ---- Controller lifecycle -----------------------------------------------------

void feedbackBurstStaysPacedAndBounded() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);
    assert(!controller->establishFeedbackBaseline(true));
    asb::devices::FeedbackSettings settings{};
    settings.routeRumble = true;
    controller->createFeedback(settings, {});
    std::string error;
    assert(controller->startFeedback(error));
    const auto startWrites = recorder->writeCount();

    // The virtual DualSense thread delivers a burst of rumble and trigger reports.
    const auto burstStart = Clock::now();
    std::thread feeder([&controller] {
        for (int i = 0; i < 2000; ++i) {
            asb::dualsense::DualSenseFeedback feedback{};
            feedback.enableBits1 = 0x03 | 0x04 | 0x08;
            feedback.rumbleLeft = static_cast<std::uint8_t>(i % 256);
            feedback.rumbleRight = static_cast<std::uint8_t>(255 - i % 256);
            feedback.rightTriggerEffect[0] = 0x26;
            feedback.rightTriggerEffect[1] = static_cast<std::uint8_t>(i % 10);
            controller->handleFeedback(feedback);
            if (i % 50 == 0) {
                controller->updateTriggerPositions(static_cast<std::uint8_t>(i % 256), 0);
            }
        }
    });
    feeder.join();
    std::this_thread::sleep_for(150ms);
    const auto elapsed = Clock::now() - burstStart;
    controller->quiesceFeedback();

    const auto writes = recorder->snapshot();
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);
    // 2000 reports never become 2000 writes: at most one write per 16 ms,
    // plus the two stop frames from quiesce.
    const auto runtimeWrites = writes.size() - startWrites;
    // KP70C: quiesce also clears both triggers twice (4 more writes).
    assert(runtimeWrites <= static_cast<std::size_t>(elapsed / 16ms) + 8);
    assert(isZeroVibrate(writes[writes.size() - 1]) && isZeroVibrate(writes[writes.size() - 2]));
}

void baselineGuardStopsMotorsOnDestruction() {
    // Exact write counts: the KP70 family (the KP70C adds trigger clears, see the kp70c tests).
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder, fastTiming(), {}, kp70Wired());
    const auto identityWrites = recorder->writeCount();
    assert(!controller->establishFeedbackBaseline(true));
    {
        const auto writes = recorder->snapshot();
        assert(writes.size() == identityWrites + 1);
        assert(isZeroVibrate(writes.back()));
    }
    controller->createFeedback(asb::devices::FeedbackSettings{}, {});
    std::string error;
    assert(controller->startFeedback(error));
    std::this_thread::sleep_for(60ms);
    // Killed session path: no quiesce or reset, just destruction.
    controller.reset();
    const auto writes = recorder->snapshot();
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);
    assert(writes.size() >= identityWrites + 3);
    assert(isZeroVibrate(writes[writes.size() - 1]) && isZeroVibrate(writes[writes.size() - 2]));
    assert(recorder->transportsDestroyed == 1);
}

void quiesceAndResetsStopMotors() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder, fastTiming(), {}, kp70Wired());
    assert(!controller->establishFeedbackBaseline(true));
    controller->createFeedback(asb::devices::FeedbackSettings{}, {});
    std::string error;
    assert(controller->startFeedback(error));
    std::this_thread::sleep_for(60ms);

    controller->quiesceFeedback();
    auto writes = recorder->snapshot();
    assert(isZeroVibrate(writes[writes.size() - 1]) && isZeroVibrate(writes[writes.size() - 2]));
    assert(!controller->link().running());
    const auto afterQuiesce = writes.size();
    std::this_thread::sleep_for(80ms);  // the writer is stopped: nothing more goes out
    assert(recorder->writeCount() == afterQuiesce);

    assert(controller->resetRumble(error));
    writes = recorder->snapshot();
    assert(writes.size() == afterQuiesce + 2);
    assert(isZeroVibrate(writes[writes.size() - 1]) && isZeroVibrate(writes[writes.size() - 2]));

    assert(controller->resetTriggers(false, error));
    writes = recorder->snapshot();
    assert(writes.size() == afterQuiesce + 4);
    assert(isZeroVibrate(writes[writes.size() - 1]) && isZeroVibrate(writes[writes.size() - 2]));
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);

    // The guard is dismissed after a successful reset: destruction adds nothing.
    controller.reset();
    assert(recorder->writeCount() == afterQuiesce + 4);
}

void resetsReportFailuresAndAbsentControllers() {
    {
        auto recorder = std::make_shared<Recorder>();
        auto controller = openController(recorder);
        assert(!controller->establishFeedbackBaseline(true));
        const auto before = recorder->writeCount();
        std::string error;
        assert(controller->resetTriggers(true, error));  // absent: nothing to write
        assert(recorder->writeCount() == before);
        controller.reset();
        assert(recorder->writeCount() == before);
    }
    {
        auto recorder = std::make_shared<Recorder>();
        auto controller = openController(recorder);
        assert(!controller->establishFeedbackBaseline(true));
        recorder->set([](Recorder& r) { r.failWrites = true; });
        std::string error;
        assert(!controller->resetRumble(error));
        assert(!controller->resetTriggers(false, error));
        assert(error.rfind("Betop motor stop failed: ", 0) == 0);
        // Still armed: destruction tries the stop again (KP70C: None x2 per trigger, then zero vibrate x2).
        const auto before = recorder->writeCount();
        controller.reset();
        assert(recorder->writeCount() == before + 6);
    }
    {
        auto recorder = std::make_shared<Recorder>();
        auto controller = openController(recorder);
        recorder->set([](Recorder& r) { r.failWrites = true; });
        const auto failure = controller->establishFeedbackBaseline(true);
        assert(failure && failure->step == asb::devices::BaselineStep::Rumble);
    }
}

void batteryPollFeedsTheInputSource() {
    auto recorder = std::make_shared<Recorder>();
    Timing timing = fastTiming();
    timing.batteryInterval = 80ms;
    auto controller = openController(recorder, timing);
    assert(controller->battery()->percent == 75);

    // The next 0x15 reply reports 40 %, not charging.
    recorder->set([](Recorder& r) {
        r.baseInfoReply = {0x02, 0x15, 40, 0x00, 0x00, 0x00, 0x00, 0x5E, 0x01, 0x03, 0x00};
    });
    assert(!controller->establishFeedbackBaseline(false));
    controller->createFeedback(asb::devices::FeedbackSettings{}, {});
    std::string error;
    assert(controller->startFeedback(error));
    controller->beginRuntime(Clock::now());
    const auto generation = controller->link().baseInfoGeneration();
    assert(waitFor([&] { return controller->link().baseInfoGeneration() > generation; }, 2s));

    FakeInputSource input;
    std::ostringstream warnings;
    controller->tick(Clock::now(), input, warnings);
    assert(input.battery && *input.battery == 40);
    assert(input.charge == asb::dualsense::toChargeState(false, true, 40));
    assert(controller->battery()->percent == 40);
    controller->quiesceFeedback();
    const auto writes = recorder->snapshot();
    assertOnlyAllowListedWrites(writes);
    assertPaced(writes);
    assert(countCommand(writes, 0x15) >= 2);
    const auto telemetry = controller->batteryTelemetry();
    assert(telemetry.source == "betop");
    assert(telemetry.refreshes >= 2);
}

void openInputUsesTheRequestedXInputSlot() {
    auto recorder = std::make_shared<Recorder>();
    auto opened = std::make_shared<OpenedInput>();
    auto controller = openController(recorder, fastTiming(), opened);
    std::string error;
    auto input = controller->openInput(2U, error);
    assert(input);
    assert(input->backendName() == "fake-xinput");
    assert(opened->calls == 1);
    assert(opened->vid == 0x20BC && opened->pid == 0x5173);
    assert(opened->index == 2U);
    // The pad's 0x15 level (golden: 75 %, charging) wins over XInput's "100 %, full".
    asb::dualsense::DualSenseInputState state{};
    assert(input->waitForState(state, 1ms, error) == asb::platform::PhysicalInputStatus::State);
    assert(state.l2 == 42);
    assert(state.batteryPercent == 75);
    assert(state.chargeState == asb::dualsense::toChargeState(true, true, 75));
    input->setBatteryState(40, 0);
    assert(input->waitForState(state, 1ms, error) == asb::platform::PhysicalInputStatus::State);
    assert(state.batteryPercent == 40 && state.chargeState == 0);

    input = controller->openInput(std::nullopt, error);
    assert(input && opened->calls == 2 && !opened->index);
    // Opening input writes nothing to the pad.
    assert(recorder->writeCount() == 2);
}

void reportingStrings() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);
    asb::devices::FeedbackSettings settings{};
    settings.routeRumble = true;
    controller->createFeedback(settings, {});
    assert(controller->routingName() == "trigger-and-grip-motors");
    assert(controller->rumbleRouted());
    assert(controller->usesHapticThreshold());
    assert(controller->stoppedMessage() == "Betop trigger and grip motors stopped.\n");
    assert(controller->feedbackRoutingSummary().find("trigger-resistance routing enabled") !=
           std::string::npos);
    std::ostringstream summary;
    controller->writeSummary(summary, asb::devices::SummarySection::Controller);
    controller->writeSummary(summary, asb::devices::SummarySection::Rumble);
    const auto text = summary.str();
    assert(text.find("betop_model=BTP-KP70C\n") != std::string::npos);
    assert(text.find("betop_write_spacing_ms=16\n") != std::string::npos);
    assert(text.find("betop_vibrate_writes=") != std::string::npos);
    // Every summary line keeps the key=value shape.
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        assert(line.find('=') != std::string::npos && line.find(' ') == std::string::npos);
    }
    controller->releaseFeedback();
}

// ---- CLI commands (T4.1) -------------------------------------------------------

std::vector<MotorFrame> vibrateFrames(const std::vector<RecordedWrite>& writes) {
    std::vector<MotorFrame> frames;
    for (const auto& write : writes) {
        if (write.bytes.size() > 5 && write.bytes[1] == 0x16) {
            frames.push_back({write.bytes[2], write.bytes[3], write.bytes[4], write.bytes[5]});
        }
    }
    return frames;
}

bool anyFrame(const std::vector<MotorFrame>& frames,
              const std::function<bool(const MotorFrame&)>& predicate) {
    return std::any_of(frames.begin(), frames.end(), predicate);
}

struct CliRun {
    int code = -1;
    std::string out;
    std::string err;
    std::vector<RecordedWrite> writes;
    std::vector<MotorFrame> frames;
    std::chrono::milliseconds took{0};
};

using CliCommand = std::function<int(asb::devices::PhysicalController&,
                                     const asb::cli::TestRunEnvironment&)>;

// Runs one command on a fake KP70C. Whatever the command did, the pad only saw
// allow-listed, paced writes and the motors end at zero.
CliRun runCli(const CliCommand& command, std::function<bool()> stop = {}, HidDeviceInfo info = kp70cWired()) {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder, fastTiming(), {}, std::move(info));
    CliRun run;
    std::ostringstream out;
    std::ostringstream err;
    const asb::cli::TestRunEnvironment environment{std::move(stop), &out, &err};
    const auto started = Clock::now();
    run.code = command(*controller, environment);
    run.took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    run.out = out.str();
    run.err = err.str();
    controller.reset();
    run.writes = recorder->snapshot();
    run.frames = vibrateFrames(run.writes);
    assertOnlyAllowListedWrites(run.writes);
    assertPaced(run.writes);
    assert(!run.frames.empty());
    assert(run.frames.back() == MotorFrame{});
    return run;
}

CliRun runRumble(const asb::cli::RumbleTestOptions& options, std::function<bool()> stop = {},
                 HidDeviceInfo info = kp70cWired()) {
    return runCli(
        [&](asb::devices::PhysicalController& pad, const asb::cli::TestRunEnvironment& env) {
            return asb::cli::runControllerRumbleTest(pad, options, env);
        },
        std::move(stop), std::move(info));
}

void cliRumbleDrivesTheGripsThroughThePipeline() {
    asb::cli::RumbleTestOptions options;
    options.gripLeft = 200;
    options.gripRight = 90;
    options.duration = 250ms;
    const auto run = runRumble(options);
    assert(run.code == 0);
    assert(run.out.find("Using: Betop KP70C (wired) (20BC:5173)\n") == 0);
    assert(run.out.find("Betop trigger and grip motors stopped.") != std::string::npos);
    assert(anyFrame(run.frames, [](const MotorFrame& f) {
        return f == MotorFrame{200, 90, 0, 0};
    }));
    // No trigger motor was asked for.
    assert(!anyFrame(run.frames, [](const MotorFrame& f) {
        return f.triggerLeft != 0 || f.triggerRight != 0;
    }));
    // The run ends with the stop pair.
    assert(run.frames.size() >= 3);
    assert(run.frames[run.frames.size() - 2] == MotorFrame{});
}

void cliRumblePinsOnlyTheRequestedTriggerMotors() {
    asb::cli::RumbleTestOptions options;
    options.gripLeft = 10;
    options.gripRight = 20;
    options.triggerLeft = std::uint8_t{120};
    options.duration = 250ms;
    const auto left = runRumble(options, {}, kp70Wired());
    assert(left.code == 0);
    assert(anyFrame(left.frames, [](const MotorFrame& f) {
        return f == MotorFrame{10, 20, 120, 0};
    }));
    assert(!anyFrame(left.frames, [](const MotorFrame& f) { return f.triggerRight != 0; }));

    options.triggerLeft = std::nullopt;
    options.triggerRight = std::uint8_t{255};
    const auto right = runRumble(options, {}, kp70Wired());
    assert(right.code == 0);
    assert(anyFrame(right.frames, [](const MotorFrame& f) {
        return f == MotorFrame{10, 20, 0, 255};
    }));
    assert(!anyFrame(right.frames, [](const MotorFrame& f) { return f.triggerLeft != 0; }));
}

void cliRumbleStopsAtZeroOnCtrlC() {
    asb::cli::RumbleTestOptions options;
    options.gripLeft = 255;
    options.gripRight = 255;
    options.triggerLeft = std::uint8_t{255};
    options.duration = 30s;
    const auto begin = Clock::now();
    const auto run = runRumble(options, [begin] { return Clock::now() - begin > 120ms; }, kp70Wired());
    assert(run.code == 0);
    assert(run.took < 3s);
    assert(anyFrame(run.frames, [](const MotorFrame& f) { return f.gripLeft == 255; }));
}

void cliRumbleReportsABrokenPadAndNeedsABoundedRun() {
    {
        auto recorder = std::make_shared<Recorder>();
        auto controller = openController(recorder);
        recorder->set([](Recorder& r) { r.failWrites = true; });
        std::ostringstream out;
        std::ostringstream err;
        const asb::cli::TestRunEnvironment environment{{}, &out, &err};
        asb::cli::RumbleTestOptions options;
        options.duration = 100ms;
        assert(asb::cli::runControllerRumbleTest(*controller, options, environment) == 12);
        assert(err.str().find("Could not establish a stopped motor baseline") !=
               std::string::npos);
    }
    {
        // --seconds 0 would hold the motors with no process left to stop them.
        auto recorder = std::make_shared<Recorder>();
        auto controller = openController(recorder);
        std::ostringstream out;
        std::ostringstream err;
        const asb::cli::TestRunEnvironment environment{{}, &out, &err};
        asb::cli::RumbleTestOptions options;
        options.duration = 0ms;
        assert(asb::cli::runControllerRumbleTest(*controller, options, environment) == 12);
        assert(err.str().find("bounded --seconds") != std::string::npos);
        for (const auto& frame : vibrateFrames(recorder->snapshot())) assert(frame == MotorFrame{});
    }
}

asb::cli::TriggerTestOptions triggerOptions(std::string side, std::string mode,
                                            std::chrono::milliseconds duration = 700ms) {
    asb::cli::TriggerTestOptions options;
    options.side = std::move(side);
    options.mode = std::move(mode);
    options.level = 4;
    options.duration = duration;
    return options;
}

CliRun runTrigger(const asb::cli::TriggerTestOptions& options, HidDeviceInfo info = kp70Wired()) {
    return runCli(
        [&](asb::devices::PhysicalController& pad, const asb::cli::TestRunEnvironment& env) {
            return asb::cli::runControllerTriggerTest(pad, options, env);
        },
        {}, std::move(info));
}

void cliTriggerSideSelectsTheTriggerMotor() {
    const auto left = runTrigger(triggerOptions("lt", "vibration"));
    assert(left.code == 0);
    assert(anyFrame(left.frames, [](const MotorFrame& f) { return f.triggerLeft > 0; }));
    assert(!anyFrame(left.frames, [](const MotorFrame& f) {
        return f.triggerRight != 0 || f.gripLeft != 0 || f.gripRight != 0;
    }));

    const auto right = runTrigger(triggerOptions("rt", "vibration"));
    assert(right.code == 0);
    assert(anyFrame(right.frames, [](const MotorFrame& f) { return f.triggerRight > 0; }));
    assert(!anyFrame(right.frames, [](const MotorFrame& f) {
        return f.triggerLeft != 0 || f.gripLeft != 0 || f.gripRight != 0;
    }));

    const auto both = runTrigger(triggerOptions("both", "vibration"));
    assert(both.code == 0);
    assert(anyFrame(both.frames, [](const MotorFrame& f) {
        return f.triggerLeft > 0 && f.triggerRight > 0;
    }));
    assert(!anyFrame(both.frames, [](const MotorFrame& f) {
        return f.gripLeft != 0 || f.gripRight != 0;
    }));
}

void cliTriggerRendersResistanceAndPresets() {
    // The scripted sweep pulls the trigger, so position-dependent effects play.
    const auto resistance = runTrigger(triggerOptions("lt", "resistance", 1500ms));
    assert(resistance.code == 0);
    assert(anyFrame(resistance.frames, [](const MotorFrame& f) { return f.triggerLeft > 0; }));
    assert(!anyFrame(resistance.frames, [](const MotorFrame& f) { return f.triggerRight != 0; }));

    // A weapon preset that is a rhythmic train becomes vibration, a one-shot a weapon break.
    const auto train = runTrigger(triggerOptions("rt", "machinegun"));
    assert(train.code == 0);
    assert(anyFrame(train.frames, [](const MotorFrame& f) { return f.triggerRight > 0; }));
    assert(!anyFrame(train.frames, [](const MotorFrame& f) { return f.triggerLeft != 0; }));

    const auto shot = runTrigger(triggerOptions("lt", "pistol", 1500ms));
    assert(shot.code == 0);
    assert(anyFrame(shot.frames, [](const MotorFrame& f) { return f.triggerLeft >= 150; }));
    assert(!anyFrame(shot.frames, [](const MotorFrame& f) { return f.triggerRight != 0; }));

    // Normal clears: nothing but zero reaches the motors.
    const auto normal = runTrigger(triggerOptions("both", "normal", 150ms));
    assert(normal.code == 0);
    assert(!anyFrame(normal.frames, [](const MotorFrame& f) { return f != MotorFrame{}; }));
}

void cliTriggerRejectsAnUnknownModeBeforeWriting() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);
    const auto identityWrites = recorder->writeCount();
    std::ostringstream out;
    std::ostringstream err;
    const asb::cli::TestRunEnvironment environment{{}, &out, &err};
    assert(asb::cli::runControllerTriggerTest(*controller, triggerOptions("lt", "spider-feedback"),
                                              environment) == 1);
    assert(err.str().find("Unknown trigger mode") != std::string::npos);
    assert(recorder->writeCount() == identityWrites);
}

void cliClearPutsEveryMotorAtZero() {
    const auto run = runCli(
        [](asb::devices::PhysicalController& pad, const asb::cli::TestRunEnvironment& env) {
            return asb::cli::runControllerClear(pad, env);
        });
    assert(run.code == 0);
    assert(run.out == "Betop trigger and grip motors stopped.\n");
    assert(run.frames.size() == 1);

    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);
    recorder->set([](Recorder& r) { r.failWrites = true; });
    std::ostringstream out;
    std::ostringstream err;
    const asb::cli::TestRunEnvironment environment{{}, &out, &err};
    assert(asb::cli::runControllerClear(*controller, environment) == 4);
    assert(err.str().find("Error while clearing betop outputs") != std::string::npos);
}

void apexOnlyCommandsRefuseABetopPad() {
    auto recorder = std::make_shared<Recorder>();
    const auto betopFamily = asb::betop::controllerFamily(
        testEnvironment(recorder, fastTiming(), {}, {kp70cWired()}));
    asb::devices::ControllerFamily apexFamily{};
    apexFamily.name = "flydigi";
    apexFamily.findCandidates = [](std::string&) {
        return std::vector<HidDeviceInfo>{
            interfaceInfo(0x37D7, 0x2401, 0xFFA0, 0x0001, L"apex-vendor")};
    };
    asb::devices::ControllerFamily emptyApex{};
    emptyApex.name = "flydigi";
    emptyApex.findCandidates = [](std::string&) { return std::vector<HidDeviceInfo>{}; };
    auto emptyBetop = betopFamily;
    emptyBetop.findCandidates = [](std::string&) { return std::vector<HidDeviceInfo>{}; };

    const std::vector<asb::devices::ControllerFamily> betopOnly{emptyApex, betopFamily};
    const std::vector<asb::devices::ControllerFamily> both{apexFamily, betopFamily};
    const std::vector<asb::devices::ControllerFamily> apexOnly{apexFamily, emptyBetop};
    const std::vector<asb::devices::ControllerFamily> nobody{emptyApex, emptyBetop};

    std::string message;
    const auto refuse = [&](const std::vector<asb::devices::ControllerFamily>& families,
                            std::optional<std::size_t> index) {
        std::ostringstream err;
        const auto code = asb::cli::refuseOnBetop(families, index, "no resistance motor", err);
        message = err.str();
        return code;
    };
    // Only a Betop connected: one clear message, its own non-zero exit code.
    auto code = refuse(betopOnly, std::nullopt);
    assert(code == asb::cli::kExitUnsupportedOnBetop && *code != 0);
    assert(message == "not supported on Betop KP70: no resistance motor\n");
    assert(refuse(betopOnly, 0) == asb::cli::kExitUnsupportedOnBetop);
    // APEX behaviour is untouched: APEX alone, APEX picked by index, or APEX plus
    // Betop without an index (the APEX-only commands still find the one APEX).
    assert(!refuse(apexOnly, std::nullopt) && message.empty());
    assert(!refuse(apexOnly, 0));
    assert(!refuse(both, std::nullopt) && message.empty());
    assert(!refuse(both, 0));
    assert(refuse(both, 1) == asb::cli::kExitUnsupportedOnBetop);
    // Out of range or nothing connected: the command's own error stands.
    assert(!refuse(both, 7));
    assert(!refuse(nobody, std::nullopt));
    // The refusal opens nothing and writes nothing.
    assert(recorder->writeCount() == 0);
}

void triggerMotorOverrideReachesOnlyTheTriggerMotors() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder, fastTiming(), {}, kp70Wired());
    assert(!controller->establishFeedbackBaseline(true));
    asb::devices::FeedbackSettings settings{};
    settings.routeRumble = true;
    controller->createFeedback(settings, {});
    assert(controller->setTriggerMotorOverride(asb::devices::TriggerMotorLevels{7, 9}));
    std::string error;
    assert(controller->startFeedback(error));
    asb::dualsense::DualSenseFeedback rumble{};
    rumble.enableBits1 = 0x01;
    rumble.rumbleLeft = 33;
    rumble.rumbleRight = 44;
    controller->handleFeedback(rumble);
    assert(waitFor(
        [&] {
            return anyFrame(vibrateFrames(recorder->snapshot()),
                            [](const MotorFrame& f) { return f == MotorFrame{33, 44, 7, 9}; });
        },
        500ms));
    // Clearing the override hands the motors back to the pipeline.
    assert(controller->setTriggerMotorOverride(std::nullopt));
    assert(waitFor(
        [&] {
            return anyFrame(vibrateFrames(recorder->snapshot()),
                            [](const MotorFrame& f) { return f == MotorFrame{33, 44, 0, 0}; });
        },
        500ms));
    controller->quiesceFeedback();
    assertOnlyAllowListedWrites(recorder->snapshot());
}

// ---- KP70C live trigger effects (0x56) ----------------------------------------

using asb::betop::ResistanceType;

std::size_t countTrigger(const std::vector<TriggerWrite>& writes, std::uint8_t side, ResistanceType type) {
    return static_cast<std::size_t>(std::count_if(writes.begin(), writes.end(), [&](const TriggerWrite& w) {
        return w.side == side && w.effect.type == type;
    }));
}

// After the last non-None effect on `side`, the run ends with that side cleared.
bool endsCleared(const std::vector<TriggerWrite>& writes, std::uint8_t side) {
    for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
        if (it->side == side) return it->effect.type == ResistanceType::None;
    }
    return false;
}

void kp70cTriggerTestSendsLiveTriggerEffects() {
    const auto vibration = runTrigger(triggerOptions("rt", "vibration"), kp70cWired());
    assert(vibration.code == 0);
    const auto writes = triggerWrites(vibration.writes);
    assert(countTrigger(writes, 1, ResistanceType::Gun) >= 1);
    assert(countTrigger(writes, 0, ResistanceType::Gun) == 0);
    // The 0x16 trigger bytes stay 0 on the KP70C, and the grips are untouched.
    assert(!anyFrame(vibration.frames, [](const MotorFrame& f) { return f != MotorFrame{}; }));
    assert(endsCleared(writes, 0) && endsCleared(writes, 1));

    const auto resistance = runTrigger(triggerOptions("lt", "resistance", 900ms), kp70cWired());
    assert(resistance.code == 0);
    assert(countTrigger(triggerWrites(resistance.writes), 0, ResistanceType::Race) >= 1);

    const auto pistol = runTrigger(triggerOptions("rt", "pistol", 900ms), kp70cWired());
    assert(pistol.code == 0);
    assert(countTrigger(triggerWrites(pistol.writes), 1, ResistanceType::Shot) >= 1);

    // A rapid-fire preset plays at its fire rate: machinegun fires 11 shots/s -> Gun freq 8 (kicks),
    // not the generic 130 Hz test vibration (freq 100, a buzz).
    const auto machinegun = runTrigger(triggerOptions("rt", "machinegun"), kp70cWired());
    assert(machinegun.code == 0);
    bool kicks = false;
    for (const auto& w : triggerWrites(machinegun.writes)) {
        if (w.effect.type == ResistanceType::Gun) {
            assert(w.side == 1 && w.effect.frequency == 8);
            kicks = true;
        }
    }
    assert(kicks);
}

void kp70cTriggerEffectIsRefreshedThenClearedTwice() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);
    assert(!controller->establishFeedbackBaseline(true));
    asb::devices::FeedbackSettings settings{};
    settings.routeRumble = true;
    settings.triggerStrengthPercent = 100;
    controller->createFeedback(settings, {});
    std::string error;
    assert(controller->startFeedback(error));

    asb::dualsense::DualSenseFeedback feedback{};
    feedback.enableBits1 = 0x04;  // right trigger
    feedback.rightTriggerEffect = {0x21, 0xFF, 0x03, 0xFF, 0xFF, 0xFF, 0x3F};  // feedback, all zones, strength 8
    const auto started = Clock::now();
    // The game re-sends the same effect at 60 Hz: that alone must not cause extra writes.
    while (Clock::now() - started < 1300ms) {
        controller->handleFeedback(feedback);
        std::this_thread::sleep_for(16ms);
    }
    auto writes = triggerWrites(recorder->snapshot());
    const auto races = countTrigger(writes, 1, ResistanceType::Race);
    assert(races >= 3 && races <= 4);  // the first send plus a refresh every 500 ms
    for (const auto& w : writes) {
        if (w.effect.type == ResistanceType::Race) assert(w.side == 1 && w.effect.start == 0 && w.effect.strength == 100);
    }

    // Off: after the 100 ms hold, None goes out twice and then nothing more.
    feedback.rightTriggerEffect = {};
    controller->handleFeedback(feedback);
    std::this_thread::sleep_for(900ms);
    writes = triggerWrites(recorder->snapshot());
    std::size_t nonesAfterLastRace = 0;
    for (auto it = writes.rbegin(); it != writes.rend() && it->effect.type != ResistanceType::Race; ++it) {
        if (it->side == 1) ++nonesAfterLastRace;
    }
    assert(nonesAfterLastRace == 2);
    controller->quiesceFeedback();
    const auto all = recorder->snapshot();
    assertOnlyAllowListedWrites(all);
    assertPaced(all);
}

void kp70cBaselineQuiesceAndGuardClearBothTriggers() {
    auto recorder = std::make_shared<Recorder>();
    {
        auto controller = openController(recorder);
        const auto before = recorder->writeCount();
        assert(!controller->establishFeedbackBaseline(true));
        auto writes = triggerWrites(recorder->snapshot());
        assert(countTrigger(writes, 0, ResistanceType::None) == 2);
        assert(countTrigger(writes, 1, ResistanceType::None) == 2);
        assert(recorder->writeCount() == before + 1 + 4);  // zero vibrate, then None x2 per side

        controller->quiesceFeedback();
        writes = triggerWrites(recorder->snapshot());
        assert(countTrigger(writes, 0, ResistanceType::None) == 4);
        assert(countTrigger(writes, 1, ResistanceType::None) == 4);

        std::string error;
        assert(controller->resetTriggers(false, error));
        writes = triggerWrites(recorder->snapshot());
        assert(countTrigger(writes, 1, ResistanceType::None) == 6);
        // Destruction with the guard armed clears them once more.
    }
    const auto writes = triggerWrites(recorder->snapshot());
    assert(countTrigger(writes, 0, ResistanceType::None) >= 6);
    assertOnlyAllowListedWrites(recorder->snapshot());
}

void kp70cHasNoTriggerMotorOverride() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);
    assert(!controller->setTriggerMotorOverride(asb::devices::TriggerMotorLevels{7, 9}));
    assert(controller->setTriggerMotorOverride(std::nullopt));
    std::ostringstream out;
    std::ostringstream err;
    const asb::cli::TestRunEnvironment environment{{}, &out, &err};
    asb::cli::RumbleTestOptions options;
    options.triggerLeft = std::uint8_t{120};
    options.duration = 100ms;
    assert(asb::cli::runControllerRumbleTest(*controller, options, environment) != 0);
    assert(err.str().find("--lt/--rt need trigger motors") != std::string::npos);
}

// ---- Coming back after a loss --------------------------------------------------

HidDeviceInfo kp70cDongle(std::wstring path = L"betop-kp70c-dongle-vendor") {
    return interfaceInfo(0x20BC, 0x5174, 0x00FF, 0x0003, std::move(path));
}

// A pad that can disappear and return: what is enumerated, which recorder answers on each
// path, and whether XInput sees a pad.
struct Returning {
    std::shared_ptr<Recorder> first = std::make_shared<Recorder>();
    std::vector<HidDeviceInfo> present;
    std::vector<std::pair<std::wstring, std::shared_ptr<Recorder>>> pads;
    std::vector<std::wstring> opened;
    std::optional<unsigned int> inputIndex;
    bool xinputReady = true;
    std::unique_ptr<BetopController> controller;

    explicit Returning(HidDeviceInfo info) {
        Environment environment{};
        environment.timing = fastTiming();
        environment.enumerate = [this](std::string&) { return present; };
        environment.openTransport = [this](const HidDeviceInfo& wanted, std::string& error) {
            opened.push_back(wanted.path);
            for (const auto& [path, recorder] : pads) {
                if (path == wanted.path) return fakeTransport(wanted, recorder);
            }
            error = "fake open failure";
            return TransportPtr{};
        };
        environment.openInput = [this](const HidDeviceInfo&, std::optional<unsigned int> index,
                                       std::string& error)
            -> std::unique_ptr<asb::platform::PhysicalInputSource> {
            inputIndex = index;
            if (xinputReady) return std::make_unique<FakeInputSource>();
            error = "no XInput pad";
            return {};
        };
        std::string error;
        bool unanswered = false;
        controller = BetopController::open(fakeTransport(std::move(info), first), {}, error,
                                           unanswered, environment);
        assert(controller);
        assert(!controller->establishFeedbackBaseline(true));
    }

    // What the session does when the pad is lost.
    HidDeviceInfo lose() {
        const auto lost = controller->info();
        controller->releaseFeedback();
        controller->releaseTransport();
        return lost;
    }
    std::shared_ptr<Recorder> plug(const HidDeviceInfo& info) {
        auto recorder = std::make_shared<Recorder>();
        present.push_back(info);
        pads.emplace_back(info.path, recorder);
        return recorder;
    }
};

void lostPadReturnsOnTheSameInterface() {
    Returning pad(kp70cDongle());
    std::string error;
    assert(pad.controller->startFeedback(error));
    const auto lost = pad.lose();
    assert(pad.first->transportsDestroyed == 1);
    assert(!pad.controller->link().running());

    // Nothing there yet: a plain "not yet", so the session keeps waiting.
    assert(!pad.controller->reacquire(lost, true, {}, error));
    assert(error == "the controller is not visible yet");

    const auto back = pad.plug(kp70cDongle());
    error.clear();
    assert(pad.controller->reacquire(lost, true, {}, error));
    assert(countCommand(back->snapshot(), 0x15) == 1);

    // The session's order: neutral outputs, writer, then a new translator.
    assert(!pad.controller->restoreFeedbackBaseline());
    assert(pad.controller->resumeFeedbackWriter(error));
    pad.controller->createFeedback({}, {});
    pad.controller->beginRuntime(Clock::now());
    assert(waitFor([&] { return countCommand(back->snapshot(), 0x21) >= 1; }, 1000ms));
    assert(!pad.controller->feedbackFailed());
    pad.controller->quiesceFeedback();
    assertOnlyAllowListedWrites(back->snapshot());
    assertPaced(back->snapshot());
}

void silentOrInputlessPadKeepsTheSessionWaiting() {
    Returning pad(kp70cDongle());
    const auto lost = pad.lose();
    const auto back = pad.plug(kp70cDongle());

    // The dongle stays plugged in while the pad is off: it opens, but nobody answers.
    back->set([](Recorder& r) { r.answerBaseInfo = false; });
    std::string error;
    assert(!pad.controller->reacquire(lost, true, {}, error));
    assert(error.find("0x15") != std::string::npos);
    assert(back->transportsDestroyed == 1);

    // It answers, but Windows has no XInput pad for it yet.
    back->set([](Recorder& r) { r.answerBaseInfo = true; });
    pad.xinputReady = false;
    assert(!pad.controller->reacquire(lost, true, {}, error));
    assert(error == "the controller is not sending input yet: no XInput pad");
    assert(back->transportsDestroyed == 2);
    // A failed attempt leaves the controller as it was: still the lost pad, still closed.
    assert(pad.controller->info().path == lost.path);
    assert(!pad.controller->resumeFeedbackWriter(error));

    pad.xinputReady = true;
    assert(pad.controller->reacquire(lost, true, {}, error));
}

void padMovesBetweenDongleAndCable() {
    // Playing over the dongle, then plugging the cable in to charge. The dongle stays visible.
    Returning pad(kp70cDongle());
    const auto lost = pad.lose();
    const auto dongle = pad.plug(kp70cDongle());
    dongle->set([](Recorder& r) { r.answerBaseInfo = false; });
    const auto cable = pad.plug(kp70cWired());
    std::string error;
    assert(pad.controller->reacquire(lost, true, {}, error));
    assert(pad.controller->info().path == kp70cWired().path);
    assert(pad.controller->describe() == "Betop KP70C (wired)");
    assert(countCommand(cable->snapshot(), 0x15) == 1);
}

void anotherPadNeverTakesTheSessionOver() {
    std::string error;
    {
        // A different model, even as the only pad.
        Returning pad(kp70cDongle());
        const auto lost = pad.lose();
        pad.plug(kp70Wired());
        assert(!pad.controller->reacquire(lost, true, {}, error));
        assert(pad.opened.empty());
    }
    {
        // The same model on the other connection, but the session started with several pads.
        Returning pad(kp70cDongle());
        const auto lost = pad.lose();
        pad.plug(kp70cWired());
        assert(!pad.controller->reacquire(lost, false, {}, error));
        assert(pad.opened.empty());
    }
    {
        // Two cabled pads of the model: no way to tell which one it was.
        Returning pad(kp70cDongle());
        const auto lost = pad.lose();
        pad.plug(kp70cWired());
        pad.plug(interfaceInfo(0x20BC, 0x5173, 0x00FF, 0x0003, L"second-kp70c"));
        assert(!pad.controller->reacquire(lost, true, {}, error));
        assert(pad.opened.empty());
    }
}

void stoppingWhileThePadIsAwayIsClean() {
    Returning pad(kp70cDongle());
    pad.lose();
    std::string error;
    pad.controller->quiesceFeedback();
    assert(pad.controller->resetRumble(error));  // nothing left to stop
    assert(pad.controller->resetTriggers(true, error));
    assert(error.empty());
    assert(!pad.controller->feedbackFailure());
}

void reacquireStopsOnRequestAndKeepsTheXInputSlot() {
    Returning pad(kp70cDongle());
    std::string error;
    assert(pad.controller->openInput(2U, error));
    const auto lost = pad.lose();
    const auto back = pad.plug(kp70cDongle());
    assert(!pad.controller->reacquire(lost, true, [] { return true; }, error));
    assert(back->writeCount() == 0);
    pad.inputIndex.reset();
    assert(pad.controller->reacquire(lost, true, {}, error));
    assert(pad.inputIndex == 2U);
}

void kp70FamilyNeverSends0x56() {
    const auto run = runTrigger(triggerOptions("both", "vibration"), kp70Wired());
    assert(run.code == 0);
    assert(triggerWrites(run.writes).empty());
}

} // namespace

int main() {
    modelTableMatchesGolden();
    enumerationKeepsOnlyVendorCollections();
    identityAcceptsBaseInfoReply();
    identitySilentPadIsUnanswered();
    identityRejectsWrongInterfacesAndErrors();
    writerPacesAndKeepsOnlyTheNewestFrame();
    keepaliveFollowsItsCadence();
    keepaliveIsNotStarvedByABusyEffect();
    nonZeroFrameIsRefreshed();
    repeatedWriteFailuresLatch();
    feedbackBurstStaysPacedAndBounded();
    baselineGuardStopsMotorsOnDestruction();
    quiesceAndResetsStopMotors();
    resetsReportFailuresAndAbsentControllers();
    batteryPollFeedsTheInputSource();
    openInputUsesTheRequestedXInputSlot();
    reportingStrings();
    cliRumbleDrivesTheGripsThroughThePipeline();
    cliRumblePinsOnlyTheRequestedTriggerMotors();
    cliRumbleStopsAtZeroOnCtrlC();
    cliRumbleReportsABrokenPadAndNeedsABoundedRun();
    cliTriggerSideSelectsTheTriggerMotor();
    cliTriggerRendersResistanceAndPresets();
    cliTriggerRejectsAnUnknownModeBeforeWriting();
    cliClearPutsEveryMotorAtZero();
    apexOnlyCommandsRefuseABetopPad();
    triggerMotorOverrideReachesOnlyTheTriggerMotors();
    kp70cTriggerTestSendsLiveTriggerEffects();
    kp70cTriggerEffectIsRefreshedThenClearedTwice();
    kp70cBaselineQuiesceAndGuardClearBothTriggers();
    kp70cHasNoTriggerMotorOverride();
    kp70FamilyNeverSends0x56();
    lostPadReturnsOnTheSameInterface();
    silentOrInputlessPadKeepsTheSessionWaiting();
    padMovesBetweenDongleAndCable();
    anotherPadNeverTakesTheSessionOver();
    stoppingWhileThePadIsAwayIsClean();
    reacquireStopsOnRequestAndKeepsTheXInputSlot();
    std::cout << "All Betop controller tests passed.\n";
    return 0;
}
