#pragma once

#include "dualsense/DualSenseFeedback.h"

#include <chrono>
#include <cstdint>
#include <memory>

// Contract between BetopController (T3.2) and the feedback translation (T3.4).
// Turns DualSense output reports into the four motor levels a KP70 accepts in
// its 0x16 vibrate command. Pure: no I/O, no threads, time is passed in.
namespace asb::betop {

struct MotorFrame {
    std::uint8_t gripLeft = 0;
    std::uint8_t gripRight = 0;
    std::uint8_t triggerLeft = 0;
    std::uint8_t triggerRight = 0;

    friend bool operator==(const MotorFrame&, const MotorFrame&) = default;
};

struct TranslatorSettings {
    unsigned triggerStrengthPercent = 100;   // 0..200, scales trigger motors
    unsigned vibrationStrengthPercent = 100; // 0..200, scales grip motors, saturates at 255
    unsigned hapticThresholdPercent = 12;    // audio-haptic energy below this is ignored
    bool routeRumble = true;                 // false: grip motors stay off
};

class FeedbackTranslator {
public:
    using Clock = std::chrono::steady_clock;

    explicit FeedbackTranslator(TranslatorSettings settings = {});
    ~FeedbackTranslator();
    FeedbackTranslator(const FeedbackTranslator&) = delete;
    FeedbackTranslator& operator=(const FeedbackTranslator&) = delete;

    // Feeds one report from the virtual DualSense. Not thread-safe; the caller serialises.
    void onFeedback(const dualsense::DualSenseFeedback& feedback, Clock::time_point now);
    // Latest physical trigger travel (0..255) for position-dependent effects.
    void onTriggerPositions(std::uint8_t left, std::uint8_t right);
    // Motor levels to send now. Rhythmic effects advance with `now`.
    [[nodiscard]] MotorFrame tick(Clock::time_point now);
    // Back to silence; the next tick returns an all-zero frame.
    void reset();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace asb::betop
