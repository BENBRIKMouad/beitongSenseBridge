#ifdef NDEBUG
#undef NDEBUG
#endif

#include "betop/BetopFeedbackTranslator.h"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <vector>

namespace {

using asb::betop::FeedbackTranslator;
using asb::betop::MotorFrame;
using asb::betop::ResistanceEffect;
using asb::betop::ResistancePair;
using asb::betop::ResistanceType;
using asb::betop::TranslatorSettings;
using asb::dualsense::DualSenseFeedback;
using asb::dualsense::FeedbackKind;
using Clock = FeedbackTranslator::Clock;
using Effect = std::array<std::uint8_t, 11>;

constexpr std::uint8_t kCompatibleVibration = 0x01;
constexpr std::uint8_t kRightTrigger = 0x04;
constexpr std::uint8_t kLeftTrigger = 0x08;
constexpr int kTickMs = 16;

Clock::time_point at(int ms) { return Clock::time_point{} + std::chrono::milliseconds(ms); }

DualSenseFeedback rumble(std::uint8_t left, std::uint8_t right) {
    DualSenseFeedback feedback;
    feedback.enableBits1 = kCompatibleVibration;
    feedback.rumbleLeft = left;
    feedback.rumbleRight = right;
    return feedback;
}

DualSenseFeedback triggers(std::optional<Effect> left, std::optional<Effect> right) {
    DualSenseFeedback feedback;
    if (left) {
        feedback.enableBits1 |= kLeftTrigger;
        feedback.leftTriggerEffect = *left;
    }
    if (right) {
        feedback.enableBits1 |= kRightTrigger;
        feedback.rightTriggerEffect = *right;
    }
    return feedback;
}

DualSenseFeedback audio(std::uint16_t left, std::uint16_t right) {
    DualSenseFeedback feedback;
    feedback.kind = FeedbackKind::AudioHaptics;
    feedback.leftEnergy = feedback.leftPeak = feedback.leftTransient = left;
    feedback.rightEnergy = feedback.rightPeak = feedback.rightTransient = right;
    return feedback;
}

// Native zone effect: strengths[zone] is 1..8, or 0 for an inactive zone.
Effect zoned(std::uint8_t type, const std::array<unsigned, 10>& strengths, std::uint8_t frequency = 0) {
    Effect bytes{type};
    unsigned mask = 0;
    std::uint32_t packed = 0;
    for (unsigned zone = 0; zone < 10; ++zone) {
        if (strengths[zone] == 0) continue;
        mask |= 1U << zone;
        packed |= static_cast<std::uint32_t>(strengths[zone] - 1U) << (zone * 3U);
    }
    bytes[1] = static_cast<std::uint8_t>(mask);
    bytes[2] = static_cast<std::uint8_t>(mask >> 8U);
    for (unsigned index = 0; index < 4; ++index) {
        bytes[3 + index] = static_cast<std::uint8_t>(packed >> (index * 8U));
    }
    if (type == 0x26) bytes[9] = frequency;
    return bytes;
}

std::array<unsigned, 10> uniform(unsigned strength, unsigned firstZone = 0) {
    std::array<unsigned, 10> strengths{};
    for (unsigned zone = firstZone; zone < 10; ++zone) strengths[zone] = strength;
    return strengths;
}

Effect twoZone(std::uint8_t type, unsigned first, unsigned last, std::uint8_t b3) {
    const unsigned mask = (1U << first) | (1U << last);
    return {type, static_cast<std::uint8_t>(mask), static_cast<std::uint8_t>(mask >> 8U), b3};
}
Effect weapon(unsigned first, unsigned last, unsigned strength) {
    return twoZone(0x25, first, last, static_cast<std::uint8_t>(strength - 1U));
}
Effect bow(unsigned first, unsigned last, unsigned draw, unsigned snap) {
    return twoZone(0x22, first, last, static_cast<std::uint8_t>((draw - 1U) | ((snap - 1U) << 3U)));
}
Effect gallop(unsigned firstZone, unsigned lastZone, unsigned firstFoot, unsigned secondFoot,
              std::uint8_t frequency) {
    unsigned mask = 0;
    for (unsigned zone = firstZone; zone <= lastZone; ++zone) mask |= 1U << zone;
    return {0x23, static_cast<std::uint8_t>(mask), static_cast<std::uint8_t>(mask >> 8U),
            static_cast<std::uint8_t>((firstFoot << 3U) | secondFoot), frequency};
}
Effect machine(unsigned amplitudeA, unsigned amplitudeB, std::uint8_t frequency, std::uint8_t periodTenths) {
    return {0x27, 0xFF, 0x03, static_cast<std::uint8_t>(amplitudeA | (amplitudeB << 3U)), frequency,
            periodTenths};
}
const Effect kOff{};

struct Trace {
    std::vector<int> risingEdges;
    std::vector<unsigned> onRuns;
    std::vector<unsigned> offRuns;
    std::vector<std::uint8_t> levels;
};

// Samples both trigger motors every 16 ms, like the bridge's write cadence.
// Index 0 is the left trigger, 1 the right.
std::array<Trace, 2> sampleBoth(FeedbackTranslator& translator, int fromMs, int toMs) {
    std::array<Trace, 2> traces;
    std::array<bool, 2> previous{};
    std::array<unsigned, 2> run{};
    for (int ms = fromMs; ms <= toMs; ms += kTickMs) {
        const auto frame = translator.tick(at(ms));
        for (std::size_t side = 0; side < 2; ++side) {
            auto& trace = traces[side];
            const auto level = side == 0 ? frame.triggerLeft : frame.triggerRight;
            trace.levels.push_back(level);
            const bool on = level != 0;
            if (ms != fromMs && on != previous[side]) {
                (previous[side] ? trace.onRuns : trace.offRuns).push_back(run[side]);
                run[side] = 0;
                if (on) trace.risingEdges.push_back(ms);
            }
            ++run[side];
            previous[side] = on;
        }
    }
    return traces;
}

Trace sample(FeedbackTranslator& translator, bool left, int fromMs, int toMs) {
    return sampleBoth(translator, fromMs, toMs)[left ? 0 : 1];
}

double averagePeriod(const std::vector<int>& edges) {
    assert(edges.size() >= 2);
    return static_cast<double>(edges.back() - edges.front()) / static_cast<double>(edges.size() - 1);
}

bool near(double value, double expected, double tolerance) {
    return value >= expected - tolerance && value <= expected + tolerance;
}

void rumblePassthroughAndScaling() {
    {
        FeedbackTranslator translator;
        translator.onFeedback(rumble(100, 200), at(0));
        assert((translator.tick(at(0)) == MotorFrame{100, 200, 0, 0}));
        // Rumble bytes without the compatible-vibration enable bit are not a rumble update.
        auto stale = rumble(7, 7);
        stale.enableBits1 = 0;
        translator.onFeedback(stale, at(5));
        assert((translator.tick(at(16)) == MotorFrame{100, 200, 0, 0}));
        translator.onFeedback(rumble(0, 0), at(20));
        assert((translator.tick(at(32)) == MotorFrame{}));
    }
    {
        FeedbackTranslator translator({.vibrationStrengthPercent = 50});
        translator.onFeedback(rumble(100, 200), at(0));
        assert((translator.tick(at(0)) == MotorFrame{50, 100, 0, 0}));
    }
    {
        FeedbackTranslator translator({.vibrationStrengthPercent = 200});
        translator.onFeedback(rumble(100, 255), at(0));
        const auto frame = translator.tick(at(0));
        assert(frame.gripLeft > 150 && frame.gripLeft < 255);
        assert(frame.gripRight == 255); // saturates, never wraps
        translator.onFeedback(rumble(0, 1), at(1));
        const auto low = translator.tick(at(1));
        assert(low.gripLeft == 0 && low.gripRight >= 1);
    }
    {
        FeedbackTranslator translator({.vibrationStrengthPercent = 0});
        translator.onFeedback(rumble(255, 255), at(0));
        assert((translator.tick(at(0)) == MotorFrame{}));
    }
}

void routeRumbleOffKeepsGripsSilent() {
    FeedbackTranslator translator({.routeRumble = false});
    translator.onFeedback(rumble(255, 255), at(0));
    translator.onFeedback(audio(40000, 40000), at(1));
    translator.onFeedback(triggers(std::nullopt, zoned(0x21, uniform(8))), at(2));
    translator.onTriggerPositions(0, 140);
    const auto frame = translator.tick(at(16));
    assert(frame.gripLeft == 0 && frame.gripRight == 0);
    assert(frame.triggerRight == 112); // triggers are not grips
}

void audioHapticsEnvelope() {
    constexpr std::uint16_t kStrong = 40000;
    constexpr std::uint16_t kWeak = 3000;
    {
        FeedbackTranslator translator;
        translator.onFeedback(audio(kWeak, 0), at(0));
        assert((translator.tick(at(0)) == MotorFrame{}));
        translator.onFeedback(audio(kStrong, 0), at(5));
        const auto frame = translator.tick(at(5));
        assert(frame.gripLeft > 100 && frame.gripRight == 0); // channels stay separate
        const auto peak = frame.gripLeft;
        // A steady stream holds the level.
        for (int ms = 10; ms <= 100; ms += 5) translator.onFeedback(audio(kStrong, 0), at(ms));
        assert(translator.tick(at(100)).gripLeft == peak);
        // Silence decays smoothly rather than cutting.
        for (int ms = 105; ms <= 120; ms += 5) translator.onFeedback(audio(0, 0), at(ms));
        const auto fading = translator.tick(at(120)).gripLeft;
        assert(fading > 0 && fading < peak);
        const auto later = translator.tick(at(160)).gripLeft;
        assert(later < fading);
        assert(translator.tick(at(500)).gripLeft == 0);
        // Report gaps decay too (no stuck motor if the audio stream stops).
        translator.onFeedback(audio(kStrong, kStrong), at(600));
        assert(translator.tick(at(1000)).gripLeft == 0);
    }
    {
        FeedbackTranslator translator({.hapticThresholdPercent = 95});
        translator.onFeedback(audio(kStrong, kStrong), at(0));
        assert((translator.tick(at(0)) == MotorFrame{}));
    }
    {
        FeedbackTranslator translator({.hapticThresholdPercent = 0});
        translator.onFeedback(audio(kWeak, 0), at(0));
        assert(translator.tick(at(0)).gripLeft > 0);
    }
    {
        // Max-combined with rumble, then scaled once.
        FeedbackTranslator translator;
        translator.onFeedback(rumble(30, 250), at(0));
        translator.onFeedback(audio(kStrong, kStrong), at(1));
        const auto frame = translator.tick(at(1));
        assert(frame.gripLeft > 100 && frame.gripLeft < 250);
        assert(frame.gripRight == 250);
        FeedbackTranslator half({.vibrationStrengthPercent = 50});
        half.onFeedback(rumble(30, 250), at(0));
        half.onFeedback(audio(kStrong, kStrong), at(1));
        const auto scaled = half.tick(at(1));
        assert(scaled.gripLeft == frame.gripLeft / 2 && scaled.gripRight == 125);
    }
}

void resistanceZones() {
    FeedbackTranslator translator;
    translator.onFeedback(triggers(zoned(0x21, uniform(8)), std::nullopt), at(0));
    translator.onTriggerPositions(4, 0);
    assert(translator.tick(at(0)).triggerLeft == 0); // finger resting: nothing to resist
    translator.onTriggerPositions(140, 0);
    assert((translator.tick(at(16)) == MotorFrame{0, 0, 112, 0}));

    translator.onFeedback(triggers(zoned(0x21, uniform(1)), std::nullopt), at(20));
    assert(translator.tick(at(32)).triggerLeft == 28);

    // Zone 4 strength 2 (40) next to zone 5 strength 6 (88): a ramp, not a step.
    std::array<unsigned, 10> steps{};
    steps[4] = 2;
    steps[5] = 6;
    translator.onFeedback(triggers(zoned(0x21, steps), std::nullopt), at(40));
    translator.onTriggerPositions(60, 0);
    assert(translator.tick(at(48)).triggerLeft == 0); // inactive zone
    unsigned previous = 40;
    for (unsigned position = 116; position <= 140; ++position) {
        translator.onTriggerPositions(static_cast<std::uint8_t>(position), 0);
        const unsigned level = translator.tick(at(64)).triggerLeft;
        assert(level >= previous && level <= 88);
        assert(level - previous <= 3);
        previous = level;
        if (position == 128) assert(level == 64); // zone boundary: the midpoint
    }
    translator.onTriggerPositions(116, 0);
    assert(near(translator.tick(at(80)).triggerLeft, 40, 2));
}

void offClearsAfterHold() {
    FeedbackTranslator translator;
    translator.onFeedback(triggers(zoned(0x21, uniform(8)), std::nullopt), at(0));
    translator.onTriggerPositions(140, 0);
    assert(translator.tick(at(0)).triggerLeft == 112);
    translator.onFeedback(triggers(kOff, std::nullopt), at(1000));
    assert(translator.tick(at(1050)).triggerLeft == 112); // waiting to see if the game re-sets it
    assert(translator.tick(at(1100)).triggerLeft == 0);
    // Reset mode 0x05 and unsupported modes are silent too.
    translator.onFeedback(triggers(zoned(0x21, uniform(8)), std::nullopt), at(1200));
    translator.onFeedback(triggers(Effect{0x05}, std::nullopt), at(1300));
    assert(translator.tick(at(1400)).triggerLeft == 0);
    FeedbackTranslator unknown;
    unknown.onFeedback(triggers(Effect{0xFF, 1, 2, 3, 4}, Effect{0x21, 0x00, 0x04}), at(0));
    unknown.onTriggerPositions(200, 200);
    for (int ms = 0; ms < 500; ms += kTickMs) assert((unknown.tick(at(ms)) == MotorFrame{}));
}

void weaponBurst() {
    // Start zone 2 (position 52), break at zone 6 (position 154), strength 8.
    FeedbackTranslator translator;
    translator.onFeedback(triggers(std::nullopt, weapon(2, 6, 8)), at(0));
    translator.onTriggerPositions(0, 0);
    assert(translator.tick(at(0)).triggerRight == 0);
    translator.onTriggerPositions(0, 100);
    assert(translator.tick(at(16)).triggerRight == 0); // tension zone: no burst yet
    translator.onTriggerPositions(0, 160);
    assert((translator.tick(at(32)) == MotorFrame{0, 0, 0, 255}));
    assert(translator.tick(at(80)).triggerRight == 255);
    const auto fading = translator.tick(at(112)).triggerRight;
    assert(fading > 0 && fading < 255);
    assert(translator.tick(at(132)).triggerRight == 0);
    // Holding past the break, or easing back without releasing, does not re-fire.
    translator.onTriggerPositions(0, 220);
    assert(translator.tick(at(148)).triggerRight == 0);
    translator.onTriggerPositions(0, 120);
    translator.onTriggerPositions(0, 170);
    assert(translator.tick(at(164)).triggerRight == 0);
    // Releasing below the start re-arms.
    translator.onTriggerPositions(0, 40);
    translator.onTriggerPositions(0, 170);
    assert(translator.tick(at(180)).triggerRight == 255);

    // A clear plus re-set of the same effect mid-burst neither cuts nor re-fires it.
    translator.onFeedback(triggers(std::nullopt, kOff), at(190));
    assert(translator.tick(at(196)).triggerRight == 255);
    translator.onFeedback(triggers(std::nullopt, weapon(2, 6, 8)), at(200));
    assert(translator.tick(at(228)).triggerRight == 255);
    assert(translator.tick(at(300)).triggerRight == 0);

    // A bare clear mid-burst: the burst still plays out, then the effect is gone.
    translator.onTriggerPositions(0, 0);
    translator.onTriggerPositions(0, 170);
    assert(translator.tick(at(400)).triggerRight == 255);
    translator.onFeedback(triggers(std::nullopt, kOff), at(410));
    assert(translator.tick(at(448)).triggerRight == 255);
    assert(translator.tick(at(476)).triggerRight > 0);
    assert(translator.tick(at(520)).triggerRight == 0);
    translator.onTriggerPositions(0, 0);
    translator.onTriggerPositions(0, 170);
    assert(translator.tick(at(536)).triggerRight == 0);

    // Strength scales the burst; a fast press between two ticks still fires.
    FeedbackTranslator weak;
    weak.onFeedback(triggers(weapon(2, 6, 1), std::nullopt), at(0));
    weak.onTriggerPositions(0, 0);
    weak.onTriggerPositions(255, 0);
    weak.onTriggerPositions(0, 0);
    assert(weak.tick(at(16)).triggerLeft == 150);
}

void bowDrawAndRelease() {
    // Zones 1 (26) .. 7 (180), draw strength 4 (max 64), snap strength 8 (255).
    FeedbackTranslator translator;
    translator.onFeedback(triggers(bow(1, 7, 4, 8), std::nullopt), at(0));
    translator.onTriggerPositions(26, 0);
    assert(translator.tick(at(0)).triggerLeft == 0);
    translator.onTriggerPositions(103, 0);
    const auto half = translator.tick(at(16)).triggerLeft;
    translator.onTriggerPositions(170, 0);
    const auto nearlyFull = translator.tick(at(32)).triggerLeft;
    assert(half == 32 && nearlyFull == 59 && nearlyFull > half);
    translator.onTriggerPositions(185, 0);
    assert(translator.tick(at(48)).triggerLeft == 255); // release
    assert(translator.tick(at(100)).triggerLeft == 255);
    assert(translator.tick(at(160)).triggerLeft == 0); // string slack after the shot
    translator.onTriggerPositions(150, 0);
    assert(translator.tick(at(176)).triggerLeft == 0); // still slack until fully released
    translator.onTriggerPositions(20, 0);
    translator.onTriggerPositions(103, 0);
    assert(translator.tick(at(192)).triggerLeft == 32); // re-drawn
}

void vibrationCarrier() {
    {
        FeedbackTranslator translator;
        translator.onFeedback(triggers(zoned(0x26, uniform(5), 130), std::nullopt), at(0));
        const auto trace = sample(translator, true, 0, 1000);
        for (const auto level : trace.levels) assert(level == 140); // fast carrier: steady buzz
    }
    {
        // 5 Hz: 100 ms on, 100 ms off.
        FeedbackTranslator translator;
        translator.onFeedback(triggers(std::nullopt, zoned(0x26, uniform(8), 5)), at(0));
        const auto trace = sample(translator, false, 0, 2000);
        assert(trace.risingEdges.size() >= 9 && trace.risingEdges.size() <= 10);
        assert(near(averagePeriod(trace.risingEdges), 200.0, 4.0));
        for (const auto level : trace.levels) assert(level == 0 || level == 200);
    }
    {
        // 25 Hz cannot survive 16 ms writes; it is clamped to 15 Hz and each half
        // is still seen by at least two writes.
        FeedbackTranslator translator;
        translator.onFeedback(triggers(std::nullopt, zoned(0x26, uniform(3), 25)), at(0));
        const auto trace = sample(translator, false, 0, 3000);
        assert(near(averagePeriod(trace.risingEdges), 66.0, 3.0));
        for (const auto run : trace.onRuns) assert(run >= 2);
        for (const auto run : trace.offRuns) assert(run >= 2);
    }
    {
        // Zone-limited vibration follows trigger position.
        std::array<unsigned, 10> upper{};
        upper[6] = upper[7] = upper[8] = upper[9] = 4;
        FeedbackTranslator translator;
        translator.onFeedback(triggers(zoned(0x26, upper, 200), std::nullopt), at(0));
        translator.onTriggerPositions(30, 0);
        assert(translator.tick(at(0)).triggerLeft == 0);
        translator.onTriggerPositions(200, 0);
        assert(translator.tick(at(16)).triggerLeft == 120);
    }
}

void gallopingRhythm() {
    // Zones 0..9, feet at slots 0 and 4 of a 2 Hz (500 ms) cycle.
    FeedbackTranslator translator;
    translator.onFeedback(triggers(gallop(0, 9, 0, 4, 2), std::nullopt), at(0));
    const auto trace = sample(translator, true, 0, 3000);
    assert(trace.risingEdges.size() >= 11);
    assert(near(averagePeriod(trace.risingEdges), 250.0, 6.0));
    for (const auto run : trace.onRuns) assert(run >= 2 && run <= 3);
    for (const auto level : trace.levels) assert(level == 0 || level == 160);

    // Feet at slots 1 and 3: an uneven da-dum, not an even beat.
    FeedbackTranslator uneven;
    uneven.onFeedback(triggers(gallop(0, 9, 1, 3, 1), std::nullopt), at(0));
    const auto beats = sample(uneven, true, 0, 4000).risingEdges;
    assert(beats.size() >= 7);
    const int shortGap = beats[1] - beats[0];
    const int longGap = beats[2] - beats[1];
    assert(near(shortGap, 250.0, 17.0) && near(longGap, 750.0, 17.0));

    // Outside its zones (3..6) the rhythm is silent.
    FeedbackTranslator ranged;
    ranged.onFeedback(triggers(gallop(3, 6, 0, 4, 2), std::nullopt), at(0));
    ranged.onTriggerPositions(10, 0);
    assert(ranged.tick(at(0)).triggerLeft == 0);
    ranged.onTriggerPositions(120, 0);
    assert(ranged.tick(at(500)).triggerLeft == 160);
    ranged.onTriggerPositions(230, 0);
    assert(ranged.tick(at(1000)).triggerLeft == 0);
}

void machineRhythm() {
    // Amplitude 1 (60) and 6 (160), alternating over a 1.0 s period, fast carrier.
    FeedbackTranslator translator;
    translator.onFeedback(triggers(std::nullopt, machine(1, 6, 100, 10)), at(0));
    assert(translator.tick(at(100)).triggerRight == 60);
    assert(translator.tick(at(600)).triggerRight == 160);
    assert(translator.tick(at(1100)).triggerRight == 60);
    assert(translator.tick(at(1900)).triggerRight == 160);
    // Re-setting the identical effect keeps the phase.
    translator.onFeedback(triggers(std::nullopt, machine(1, 6, 100, 10)), at(1950));
    assert(translator.tick(at(2100)).triggerRight == 60);

    // A 5 Hz carrier pulses inside each half.
    FeedbackTranslator slow;
    slow.onFeedback(triggers(std::nullopt, machine(2, 7, 5, 20)), at(0));
    const auto trace = sample(slow, false, 0, 1984);
    assert(near(averagePeriod(trace.risingEdges), 200.0, 4.0));
    for (std::size_t index = 0; index < trace.levels.size(); ++index) {
        const int ms = static_cast<int>(index) * kTickMs;
        const auto level = trace.levels[index];
        assert(level == 0 || level == (ms < 1000 ? 80 : 180));
    }
}

void independentTriggers() {
    // Left gallops at 2 Hz while right vibrates at 5 Hz: each keeps its own rhythm.
    FeedbackTranslator translator;
    translator.onFeedback(triggers(gallop(0, 9, 0, 4, 2), zoned(0x26, uniform(5), 5)), at(0));
    const auto [left, right] = sampleBoth(translator, 0, 2000);
    assert(near(averagePeriod(left.risingEdges), 250.0, 6.0));
    assert(near(averagePeriod(right.risingEdges), 200.0, 4.0));
    for (const auto level : left.levels) assert(level == 0 || level == 160);
    for (const auto level : right.levels) assert(level == 0 || level == 140);

    // Left weapon fires while right resistance stays steady, and vice versa.
    FeedbackTranslator mixed;
    mixed.onFeedback(triggers(weapon(2, 6, 8), zoned(0x21, uniform(3))), at(0));
    mixed.onTriggerPositions(0, 140);
    assert((mixed.tick(at(0)) == MotorFrame{0, 0, 0, 52}));
    mixed.onTriggerPositions(200, 140);
    assert((mixed.tick(at(16)) == MotorFrame{0, 0, 255, 52}));
    mixed.onTriggerPositions(200, 200); // right travel never fires the left weapon
    assert((mixed.tick(at(200)) == MotorFrame{0, 0, 0, 52}));

    // Updating only the left effect leaves the right effect and its phase alone.
    FeedbackTranslator phased;
    phased.onFeedback(triggers(std::nullopt, zoned(0x26, uniform(5), 5)), at(0));
    phased.onFeedback(triggers(zoned(0x21, uniform(8)), std::nullopt), at(130));
    phased.onFeedback(triggers(kOff, std::nullopt), at(150));
    phased.onTriggerPositions(140, 0);
    const auto frame = phased.tick(at(250)); // right: 250 % 200 = 50 -> on half
    assert(frame.triggerLeft == 0 && frame.triggerRight == 140);
    assert(phased.tick(at(350)).triggerRight == 0);
}

void legacySimpleModes() {
    // Simple feedback (0x01): start stroke 25, force 40 -> strength 5 -> 76.
    FeedbackTranslator feedback;
    feedback.onFeedback(triggers(Effect{0x01, 25, 40}, std::nullopt), at(0));
    feedback.onTriggerPositions(100, 0);
    assert(feedback.tick(at(0)).triggerLeft == 76);
    // Simple weapon (0x02): break at stroke 90 (axis 119), force 40 -> burst 210.
    FeedbackTranslator weaponLegacy;
    weaponLegacy.onFeedback(triggers(std::nullopt, Effect{0x02, 25, 90, 40}), at(0));
    weaponLegacy.onTriggerPositions(0, 100);
    assert(weaponLegacy.tick(at(0)).triggerRight == 0);
    weaponLegacy.onTriggerPositions(0, 130);
    assert(weaponLegacy.tick(at(16)).triggerRight == 210);
}

void strengthSettings() {
    const auto run = [](unsigned percent) {
        FeedbackTranslator translator({.triggerStrengthPercent = percent});
        translator.onFeedback(triggers(zoned(0x21, uniform(8)), weapon(2, 6, 8)), at(0));
        translator.onFeedback(rumble(100, 100), at(0));
        translator.onTriggerPositions(140, 0);
        translator.onTriggerPositions(140, 200);
        return translator.tick(at(16));
    };
    const auto normal = run(100);
    const auto off = run(0);
    const auto boosted = run(200);
    assert(normal.triggerLeft == 112 && normal.triggerRight == 255);
    assert(off.triggerLeft == 0 && off.triggerRight == 0);
    assert(boosted.triggerLeft > 112 && boosted.triggerRight == 255);
    // Trigger strength never touches grips.
    assert(off.gripLeft == 100 && boosted.gripLeft == 100);
}

void resetSilences() {
    FeedbackTranslator translator;
    translator.onFeedback(rumble(200, 200), at(0));
    translator.onFeedback(audio(40000, 40000), at(0));
    translator.onFeedback(triggers(weapon(2, 6, 8), zoned(0x26, uniform(5), 5)), at(0));
    translator.onTriggerPositions(0, 0);
    translator.onTriggerPositions(200, 0);
    assert(translator.tick(at(0)) != MotorFrame{});
    translator.reset();
    assert((translator.tick(at(16)) == MotorFrame{}));
    translator.onTriggerPositions(0, 0);
    translator.onTriggerPositions(200, 200);
    for (int ms = 32; ms < 1000; ms += kTickMs) assert((translator.tick(at(ms)) == MotorFrame{}));
}

void deterministic() {
    const auto script = [] {
        FeedbackTranslator translator;
        std::vector<MotorFrame> frames;
        translator.onFeedback(triggers(gallop(0, 9, 1, 5, 3), machine(3, 5, 7, 6)), at(3));
        for (int ms = 0; ms < 1500; ms += kTickMs) {
            if (ms % 80 == 0) translator.onFeedback(audio(static_cast<std::uint16_t>(ms * 30), 0), at(ms));
            translator.onTriggerPositions(static_cast<std::uint8_t>(ms % 256), 200);
            frames.push_back(translator.tick(at(ms)));
        }
        return frames;
    };
    assert(script() == script());
}

// ---- KP70C: trigger effects become live 0x56 effects -------------------------

TranslatorSettings resistanceSettings(unsigned triggerPercent = 100) {
    TranslatorSettings settings;
    settings.triggerResistance = true;
    settings.triggerStrengthPercent = triggerPercent;
    return settings;
}

void resistanceModeSendsEffectsNotMotors() {
    FeedbackTranslator translator(resistanceSettings());
    translator.onFeedback(rumble(100, 50), at(0));
    translator.onFeedback(triggers(zoned(0x21, uniform(4, 3)), weapon(2, 6, 8)), at(0));
    translator.onTriggerPositions(200, 200);
    const auto frame = translator.tick(at(16));
    assert(frame.gripLeft == 100 && frame.gripRight == 50);   // grips unchanged
    assert(frame.triggerLeft == 0 && frame.triggerRight == 0);  // 0x16 trigger bytes do nothing on the KP70C
    const auto pair = translator.resistance(at(16));
    assert(pair.left.type == ResistanceType::Race && pair.left.start == 30 && pair.left.strength == 50);
    assert(pair.right.type == ResistanceType::Shot && pair.right.start == 20 && pair.right.range == 40);
}

void motorModeHasNoResistance() {
    FeedbackTranslator translator;  // KP70 family default
    translator.onFeedback(triggers(zoned(0x21, uniform(8)), std::nullopt), at(0));
    assert(translator.resistance(at(16)) == ResistancePair{});
}

void resistanceClearIsHeld() {
    FeedbackTranslator translator(resistanceSettings());
    translator.onFeedback(triggers(std::nullopt, zoned(0x26, uniform(8), 90)), at(0));
    assert(translator.resistance(at(10)).right.type == ResistanceType::Gun);
    // Off then the same effect again within 100 ms: no gap.
    translator.onFeedback(triggers(std::nullopt, kOff), at(20));
    assert(translator.resistance(at(60)).right.type == ResistanceType::Gun);
    translator.onFeedback(triggers(std::nullopt, zoned(0x26, uniform(8), 90)), at(80));
    assert(translator.resistance(at(200)).right.type == ResistanceType::Gun);
    // An Off that is not replaced takes effect after 100 ms.
    translator.onFeedback(triggers(std::nullopt, kOff), at(300));
    assert(translator.resistance(at(399)).right.type == ResistanceType::Gun);
    assert(translator.resistance(at(400)).right == ResistanceEffect{});
    // A side only changes when its enable bit is set.
    translator.onFeedback(triggers(zoned(0x21, uniform(2)), std::nullopt), at(500));
    const auto pair = translator.resistance(at(510));
    assert(pair.left.type == ResistanceType::Race && pair.right == ResistanceEffect{});
}

void resistanceStrengthSetting() {
    FeedbackTranslator half(resistanceSettings(50));
    half.onFeedback(triggers(zoned(0x21, uniform(8)), std::nullopt), at(0));
    assert(half.resistance(at(1)).left.strength == 50);
    FeedbackTranslator off(resistanceSettings(0));
    off.onFeedback(triggers(zoned(0x21, uniform(8)), std::nullopt), at(0));
    assert(off.resistance(at(1)).left == ResistanceEffect{});
}

void resistanceReset() {
    FeedbackTranslator translator(resistanceSettings());
    translator.onFeedback(triggers(zoned(0x21, uniform(8)), weapon(1, 5, 4)), at(0));
    translator.reset();
    assert(translator.resistance(at(1)) == ResistancePair{});
}

} // namespace

int main() {
    rumblePassthroughAndScaling();
    routeRumbleOffKeepsGripsSilent();
    audioHapticsEnvelope();
    resistanceZones();
    offClearsAfterHold();
    weaponBurst();
    bowDrawAndRelease();
    vibrationCarrier();
    gallopingRhythm();
    machineRhythm();
    independentTriggers();
    legacySimpleModes();
    strengthSettings();
    resetSilences();
    deterministic();
    resistanceModeSendsEffectsNotMotors();
    motorModeHasNoResistance();
    resistanceClearIsHeld();
    resistanceStrengthSetting();
    resistanceReset();
    std::puts("betop feedback translator tests passed");
    return 0;
}
