#ifdef NDEBUG
#undef NDEBUG
#endif

// BetopController and BetopLink against a fake HID transport. No real device,
// XInput slot or driver is touched: enumeration, transports and the input
// source all come from a test Environment.

#include "betop/BetopController.h"
#include "betop/BetopProtocol.h"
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
                                                std::shared_ptr<OpenedInput> opened = {}) {
    std::string error;
    bool unanswered = false;
    auto controller = BetopController::open(fakeTransport(kp70cWired(), recorder), {}, error,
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
void assertOnlyAllowListedWrites(const std::vector<RecordedWrite>& writes) {
    for (const auto& write : writes) {
        assert(write.bytes.size() == kGoldenFrameLen);
        assert(write.bytes[0] == kGoldenReportId);
        const auto command = write.bytes[1];
        assert(asb::betop::isAllowed(command));
        assert(std::find(kGoldenForbidden.begin(), kGoldenForbidden.end(), command) ==
               kGoldenForbidden.end());
        // The bridge never sends setFuncReset (0x36) or exitMode (0x31).
        assert(command == 0x15 || command == 0x16 || command == 0x21 || command == 0x55);
        const std::size_t meaningful = command == 0x16 ? 6 : command == 0x21 ? 4 : 2;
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
    assert(!caps.pcmHaptics && !caps.reattach);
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
    assert(text.find("Adaptive triggers: no") != std::string::npos);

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
    assert(runtimeWrites <= static_cast<std::size_t>(elapsed / 16ms) + 4);
    assert(isZeroVibrate(writes[writes.size() - 1]) && isZeroVibrate(writes[writes.size() - 2]));
}

void baselineGuardStopsMotorsOnDestruction() {
    auto recorder = std::make_shared<Recorder>();
    auto controller = openController(recorder);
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
    auto controller = openController(recorder);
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
        // Still armed: destruction tries the stop again.
        const auto before = recorder->writeCount();
        controller.reset();
        assert(recorder->writeCount() == before + 2);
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
    assert(controller->feedbackRoutingSummary().find("trigger-motor routing enabled") !=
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
    std::cout << "All Betop controller tests passed.\n";
    return 0;
}
