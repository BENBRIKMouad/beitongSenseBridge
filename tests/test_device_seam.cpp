#ifdef NDEBUG
#undef NDEBUG
#endif

// A fake controller family plugged in through the same descriptor and
// selection path the bridge session uses with the registered families.

#include "devices/ControllerSelection.h"
#include "devices/PhysicalController.h"
#include "dualsense/FeedbackRouter.h"

#include <cassert>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using asb::HidDeviceInfo;
using asb::devices::BaselineFailure;
using asb::devices::ControllerCaps;
using asb::devices::ControllerFailure;
using asb::devices::ControllerFamily;
using asb::devices::ControllerOpenFailure;
using asb::devices::ControllerSelection;
using asb::devices::FeedbackSettings;
using asb::devices::PhysicalController;
using asb::dualsense::DualSenseFeedback;
using asb::dualsense::DualSenseInputState;
using asb::dualsense::FeedbackKind;
using asb::dualsense::FeedbackRouter;

struct Recorded {
    std::vector<DualSenseFeedback> feedback;
    std::optional<FeedbackSettings> settings;
    std::uint8_t leftPosition = 0;
    std::uint8_t rightPosition = 0;
    bool baselineArmed = false;
    bool rumbleReset = false;
    bool triggersReset = false;
};

class FakeController final : public PhysicalController {
public:
    FakeController(HidDeviceInfo info, bool pcm, Recorded& recorded)
        : info_(std::move(info)), pcm_(pcm), recorded_(recorded) {}

    std::string_view familyName() const noexcept override { return "fake"; }
    ControllerCaps caps() const noexcept override {
        ControllerCaps caps{};
        caps.pcmHaptics = pcm_;
        return caps;
    }
    const HidDeviceInfo& info() const override { return info_; }
    std::string describe() const override { return "Fake pad"; }
    std::string connectionName() const override { return "wired"; }
    std::string selectionSummary() const override { return "Fake pad over USB cable"; }
    void writeIdentity(std::ostream& out) const override { out << "Verified: Fake pad\n"; }

    std::unique_ptr<asb::platform::PhysicalInputSource> openInput(
        std::optional<unsigned int>, std::string& error) override {
        error = "fake controllers have no input";
        return nullptr;
    }

    std::optional<BaselineFailure> establishFeedbackBaseline(bool) override {
        recorded_.baselineArmed = true;
        return std::nullopt;
    }
    std::optional<BaselineFailure> restoreFeedbackBaseline() override { return std::nullopt; }
    void createFeedback(const FeedbackSettings& settings, const DualSenseInputState&) override {
        recorded_.settings = settings;
        active_ = true;
    }
    void releaseFeedback() noexcept override { active_ = false; }
    void handleFeedback(const DualSenseFeedback& feedback) override {
        if (active_) recorded_.feedback.push_back(feedback);
    }
    void updateTriggerPositions(std::uint8_t left, std::uint8_t right) override {
        recorded_.leftPosition = left;
        recorded_.rightPosition = right;
    }
    bool startFeedback(std::string&) override { return true; }
    bool feedbackFailed() override { return false; }
    std::optional<ControllerFailure> feedbackFailure() const override { return std::nullopt; }
    void quiesceFeedback() noexcept override { active_ = false; }
    bool resetRumble(std::string&) override {
        recorded_.rumbleReset = true;
        return true;
    }
    bool resetTriggers(bool, std::string&) override {
        recorded_.triggersReset = true;
        return true;
    }

    std::string feedbackRoutingSummary() const override { return "Fake routing.\n"; }
    std::string_view routingName() const override { return "fake-motors"; }
    bool rumbleRouted() const override { return true; }
    bool usesHapticThreshold() const override { return true; }
    std::string_view stoppedMessage() const override { return "Fake motors stopped.\n"; }

private:
    HidDeviceInfo info_;
    bool pcm_ = false;
    Recorded& recorded_;
    bool active_ = false;
};

HidDeviceInfo interfaceAt(std::wstring path, std::uint16_t productId) {
    HidDeviceInfo info{};
    info.path = std::move(path);
    info.vendorId = 0x1234;
    info.productId = productId;
    return info;
}

// Answers identity only on interfaces listed in `answering`; the others open
// but stay silent, as a sleeping receiver does.
ControllerFamily fakeFamily(std::vector<HidDeviceInfo> interfaces,
                            std::vector<std::wstring> answering, Recorded& recorded,
                            bool pcm = false, std::string enumerationError = {}) {
    ControllerFamily family{};
    family.name = "fake";
    family.findCandidates = [interfaces, enumerationError](std::string& error) {
        if (!enumerationError.empty()) error = enumerationError;
        return interfaces;
    };
    family.open = [answering, &recorded, pcm](const HidDeviceInfo& info,
                                              const std::function<bool()>&,
                                              std::string& error, bool& identityUnanswered)
        -> std::unique_ptr<PhysicalController> {
        for (const auto& path : answering) {
            if (path == info.path) return std::make_unique<FakeController>(info, pcm, recorded);
        }
        identityUnanswered = true;
        error = "no identity reply";
        return nullptr;
    };
    return family;
}

ControllerFamily emptyFamily() {
    ControllerFamily family{};
    family.name = "empty";
    family.findCandidates = [](std::string&) { return std::vector<HidDeviceInfo>{}; };
    family.open = [](const HidDeviceInfo&, const std::function<bool()>&, std::string& error,
                     bool&) -> std::unique_ptr<PhysicalController> {
        error = "never called";
        return nullptr;
    };
    return family;
}

void selectsFirstAnsweringCandidateAcrossFamilies() {
    Recorded recorded;
    const ControllerFamily families[] = {
        emptyFamily(),
        fakeFamily({interfaceAt(L"fake-0", 1), interfaceAt(L"fake-1", 2)}, {L"fake-1"},
                   recorded),
    };
    std::string error;
    auto failure = ControllerOpenFailure::Other;
    ControllerSelection selection{};
    const auto controller = asb::devices::openFirstVerifiedController(
        families, {}, error, failure, selection);
    assert(controller);
    assert(controller->familyName() == "fake");
    assert(controller->info().path == L"fake-1");
    assert(selection.candidates == 2);
    assert(selection.selected == 1);
}

void candidatesKeepFamilyOrder() {
    Recorded recorded;
    const ControllerFamily families[] = {
        fakeFamily({interfaceAt(L"a-0", 1)}, {L"a-0"}, recorded),
        fakeFamily({interfaceAt(L"b-0", 2), interfaceAt(L"b-1", 3)}, {}, recorded),
    };
    std::string error;
    const auto candidates = asb::devices::findControllerCandidates(families, error);
    assert(error.empty());
    assert(candidates.size() == 3);
    assert(candidates[0].family == &families[0] && candidates[0].info.path == L"a-0");
    assert(candidates[1].family == &families[1] && candidates[1].info.path == L"b-0");
    assert(candidates[2].family == &families[1] && candidates[2].info.path == L"b-1");

    auto failure = ControllerOpenFailure::Other;
    const auto byIndex = asb::devices::openControllerAt(families, 0, {}, error, failure);
    assert(byIndex && byIndex->info().path == L"a-0");
}

void reportsSelectionFailures() {
    Recorded recorded;
    {
        const ControllerFamily families[] = {emptyFamily()};
        std::string error;
        auto failure = ControllerOpenFailure::Other;
        assert(!asb::devices::openControllerAt(families, std::nullopt, {}, error, failure));
        assert(error == asb::devices::kNoControllerCandidates);
    }
    {
        const ControllerFamily families[] = {
            fakeFamily({}, {}, recorded, false, "enumeration failed")};
        std::string error;
        auto failure = ControllerOpenFailure::Other;
        assert(!asb::devices::openControllerAt(families, std::nullopt, {}, error, failure));
        assert(error == "enumeration failed");
    }
    {
        const ControllerFamily families[] = {
            fakeFamily({interfaceAt(L"x", 1), interfaceAt(L"y", 2)}, {L"x", L"y"}, recorded)};
        std::string error;
        auto failure = ControllerOpenFailure::Other;
        assert(!asb::devices::openControllerAt(families, std::nullopt, {}, error, failure));
        assert(error == asb::devices::severalControllersError(2));
        error.clear();
        assert(!asb::devices::openControllerAt(families, 2, {}, error, failure));
        assert(error == "Device index is out of range. Run 'list' first.");
    }
    {
        const ControllerFamily families[] = {
            fakeFamily({interfaceAt(L"x", 1), interfaceAt(L"y", 2)}, {}, recorded)};
        std::string error;
        auto failure = ControllerOpenFailure::Other;
        ControllerSelection selection{};
        assert(!asb::devices::openFirstVerifiedController(families, {}, error, failure,
                                                          selection));
        assert(failure == ControllerOpenFailure::IdentityUnanswered);
        assert(error.find("None of the 2 APEX vendor interfaces") == 0);
        assert(error.find("[1] no identity reply") != std::string::npos);
    }
    {
        const ControllerFamily families[] = {
            fakeFamily({interfaceAt(L"solo", 1)}, {}, recorded)};
        std::string error;
        auto failure = ControllerOpenFailure::Other;
        ControllerSelection selection{};
        assert(!asb::devices::openFirstVerifiedController(families, {}, error, failure,
                                                          selection));
        assert(failure == ControllerOpenFailure::IdentityUnanswered);
        assert(error == "no identity reply");
        assert(selection.candidates == 0);
    }
}

void feedbackReachesTheSelectedController() {
    Recorded recorded;
    const ControllerFamily families[] = {
        fakeFamily({interfaceAt(L"pad", 1)}, {L"pad"}, recorded, true)};
    std::string error;
    auto failure = ControllerOpenFailure::Other;
    ControllerSelection selection{};
    auto controller = asb::devices::openFirstVerifiedController(
        families, {}, error, failure, selection);
    assert(controller);
    assert(controller->caps().pcmHaptics);
    assert(!controller->establishFeedbackBaseline(true));
    assert(recorded.baselineArmed);

    FeedbackSettings settings{};
    settings.routeRumble = true;
    settings.vibrationStrengthPercent = 150;
    controller->createFeedback(settings, DualSenseInputState{});
    assert(recorded.settings && recorded.settings->vibrationStrengthPercent == 150);

    FeedbackRouter router;
    std::vector<DualSenseFeedback> alsoSeen;
    router.attach(asb::devices::feedbackSinkFor(
        *controller, [&alsoSeen](const DualSenseFeedback& feedback) {
            alsoSeen.push_back(feedback);
        }));

    DualSenseFeedback rumble{};
    rumble.kind = FeedbackKind::HidOutput;
    rumble.enableBits1 = 0x03;
    rumble.rumbleLeft = 200;
    rumble.rumbleRight = 40;
    router.route(rumble);

    DualSenseFeedback trigger{};
    trigger.kind = FeedbackKind::HidOutput;
    trigger.enableBits1 = 0x04;
    trigger.rightTriggerEffect[0] = 0x26;
    trigger.rightTriggerEffect[1] = 9;
    router.route(trigger);

    // Rich feedback is not flattened on the way: PCM blocks arrive intact.
    DualSenseFeedback waveform{};
    waveform.kind = FeedbackKind::AudioHapticWaveform;
    waveform.audioSequence = 7;
    waveform.leftHapticSamples[3] = -1234;
    router.route(waveform);

    assert(recorded.feedback.size() == 3);
    assert(alsoSeen.size() == 3);
    assert(recorded.feedback[0].rumbleLeft == 200 && recorded.feedback[0].rumbleRight == 40);
    assert(recorded.feedback[1].rightTriggerEffect[0] == 0x26);
    assert(recorded.feedback[2].kind == FeedbackKind::AudioHapticWaveform);
    assert(recorded.feedback[2].audioSequence == 7);
    assert(recorded.feedback[2].leftHapticSamples[3] == -1234);

    controller->updateTriggerPositions(12, 240);
    assert(recorded.leftPosition == 12 && recorded.rightPosition == 240);

    // A reattach detaches, rebuilds the pipeline, and reattaches: the router
    // replays the last trigger effect into the rebuilt pipeline.
    router.detach();
    controller->releaseFeedback();
    controller->createFeedback(settings, DualSenseInputState{});
    router.attach(asb::devices::feedbackSinkFor(*controller));
    assert(recorded.feedback.size() == 4);
    assert(recorded.feedback[3].rightTriggerEffect[0] == 0x26);

    controller->quiesceFeedback();
    router.route(rumble);
    assert(recorded.feedback.size() == 4);
    std::string resetError;
    assert(controller->resetRumble(resetError) && recorded.rumbleReset);
    assert(controller->resetTriggers(false, resetError) && recorded.triggersReset);
}

void triggerMotorOverrideDefaultsToUnsupported() {
    // A family without trigger motors of its own refuses the diagnostic override,
    // so test-rumble --lt/--rt fails cleanly instead of silently doing nothing.
    Recorded recorded;
    const ControllerFamily families[] = {fakeFamily({interfaceAt(L"fake-0", 1)}, {L"fake-0"},
                                                    recorded)};
    std::string error;
    auto failure = ControllerOpenFailure::Other;
    const auto controller = asb::devices::openControllerAt(families, std::nullopt, {}, error,
                                                           failure);
    assert(controller);
    assert(!controller->setTriggerMotorOverride(asb::devices::TriggerMotorLevels{1, 2}));
    assert(!controller->setTriggerMotorOverride(std::nullopt));
}

} // namespace

int main() {
    selectsFirstAnsweringCandidateAcrossFamilies();
    candidatesKeepFamilyOrder();
    reportsSelectionFailures();
    feedbackReachesTheSelectedController();
    triggerMotorOverrideDefaultsToUnsupported();
    std::cout << "device seam tests passed\n";
    return 0;
}
