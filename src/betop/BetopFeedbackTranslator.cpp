#include "betop/BetopFeedbackTranslator.h"

// Placeholder so BetopController can link while T3.4 writes the real translation.
namespace asb::betop {

struct FeedbackTranslator::State {
    TranslatorSettings settings;
};

FeedbackTranslator::FeedbackTranslator(TranslatorSettings settings)
    : state_(std::make_unique<State>(State{settings})) {}

FeedbackTranslator::~FeedbackTranslator() = default;

void FeedbackTranslator::onFeedback(const dualsense::DualSenseFeedback& feedback,
                                    Clock::time_point now) {
    (void)feedback;
    (void)now;
}

void FeedbackTranslator::onTriggerPositions(std::uint8_t left, std::uint8_t right) {
    (void)left;
    (void)right;
}

MotorFrame FeedbackTranslator::tick(Clock::time_point now) {
    (void)now;
    return {};
}

void FeedbackTranslator::reset() {}

} // namespace asb::betop
