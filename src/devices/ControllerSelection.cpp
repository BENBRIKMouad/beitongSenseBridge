#include "devices/ControllerSelection.h"

#include "diagnostics/HidDiagnostics.h"

#include <utility>

namespace asb::devices {

std::string severalControllersError(std::size_t count) {
    return "Several APEX controllers are connected (" + std::to_string(count) +
           " vendor interfaces). BeitongSenseBridge drives one controller at a time: "
           "switch off or unplug the other controllers, or pass the index printed by "
           "the 'BeitongSenseBridge.exe list' command.";
}

std::vector<ControllerCandidate> findControllerCandidates(
    std::span<const ControllerFamily> families, std::string& error) {
    std::vector<ControllerCandidate> candidates;
    for (const auto& family : families) {
        std::string familyError;
        for (auto& info : family.findCandidates(familyError)) {
            candidates.push_back(ControllerCandidate{&family, std::move(info)});
        }
        if (!familyError.empty()) {
            error = error.empty() ? std::move(familyError) : error + "; " + familyError;
        }
    }
    return candidates;
}

std::unique_ptr<PhysicalController> openControllerAt(
    std::span<const ControllerFamily> families, std::optional<std::size_t> requested,
    const std::function<bool()>& shouldStop, std::string& error,
    ControllerOpenFailure& failure) {
    failure = ControllerOpenFailure::Other;
    const auto candidates = findControllerCandidates(families, error);
    if (!error.empty() && candidates.empty()) return nullptr;
    if (candidates.empty()) {
        error = std::string(kNoControllerCandidates);
        return nullptr;
    }
    if (!requested && candidates.size() > 1) {
        error = severalControllersError(candidates.size());
        return nullptr;
    }
    const auto index = requested.value_or(0);
    if (index >= candidates.size()) {
        error = "Device index is out of range. Run 'list' first.";
        return nullptr;
    }
    bool identityUnanswered = false;
    auto controller = candidates[index].family->open(
        candidates[index].info, shouldStop, error, identityUnanswered);
    if (!controller && identityUnanswered) failure = ControllerOpenFailure::IdentityUnanswered;
    return controller;
}

std::unique_ptr<PhysicalController> openFirstVerifiedController(
    std::span<const ControllerFamily> families, const std::function<bool()>& shouldStop,
    std::string& error, ControllerOpenFailure& failure, ControllerSelection& selection) {
    failure = ControllerOpenFailure::Other;
    selection = {};
    const auto candidates = findControllerCandidates(families, error);
    if (candidates.size() <= 1) {
        error.clear();
        return openControllerAt(families, std::nullopt, shouldStop, error, failure);
    }
    error.clear();
    selection.candidates = candidates.size();
    std::unique_ptr<PhysicalController> controller;
    std::size_t unanswered = 0;
    std::string lastError;
    const auto chosen = diagnostics::firstVerifiedCandidate(
        candidates.size(),
        [&](std::size_t index) {
            std::string attemptError;
            bool identityUnanswered = false;
            auto opened = candidates[index].family->open(
                candidates[index].info, shouldStop, attemptError, identityUnanswered);
            if (opened) {
                controller = std::move(opened);
                return true;
            }
            if (identityUnanswered) ++unanswered;
            lastError = "[" + std::to_string(index) + "] " + attemptError;
            return false;
        },
        shouldStop);
    if (!chosen) {
        if (unanswered == candidates.size()) failure = ControllerOpenFailure::IdentityUnanswered;
        error = "None of the " + std::to_string(candidates.size()) +
                " APEX vendor interfaces answered the identity check; last error: " + lastError;
        return nullptr;
    }
    selection.selected = *chosen;
    return controller;
}

dualsense::FeedbackRouter::Sink feedbackSinkFor(PhysicalController& controller,
                                                dualsense::FeedbackRouter::Sink also) {
    return [&controller, also = std::move(also)](const dualsense::DualSenseFeedback& feedback) {
        controller.handleFeedback(feedback);
        if (also) also(feedback);
    };
}

} // namespace asb::devices
