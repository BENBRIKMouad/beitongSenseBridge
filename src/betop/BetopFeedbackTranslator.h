#pragma once

#include "betop/BetopProtocol.h"
#include "dualsense/DualSenseFeedback.h"

#include <chrono>
#include <cstdint>
#include <memory>

// Contract between BetopController (T3.2) and the feedback translation (T3.4).
// Turns DualSense output reports into the four motor levels a KP70 accepts in
// its 0x16 vibrate command, and on the KP70C into live 0x56 trigger effects
// (docs/design/betop-trigger-resistance.md). Pure: no I/O, no threads, time is passed in.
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
    // KP70C: trigger effects become 0x56 effects (resistance()) and the 0x16 trigger bytes stay 0,
    // since the KP70C ignores them. Off (KP70 family): the old trigger-motor rendering.
    bool triggerResistance = false;
};

// The 0x56 effect each trigger should have now. None when nothing is set.
struct ResistancePair {
    ResistanceEffect left;
    ResistanceEffect right;

    friend bool operator==(const ResistancePair&, const ResistancePair&) = default;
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
    // With triggerResistance: the 0x56 effect per side, after the 100 ms clear hold and the
    // trigger strength setting. Without it: always None.
    [[nodiscard]] ResistancePair resistance(Clock::time_point now);
    // Back to silence; the next tick returns an all-zero frame.
    void reset();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace asb::betop
