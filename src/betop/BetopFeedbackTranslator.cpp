#include "betop/BetopFeedbackTranslator.h"

#include "betop/BetopTriggerResistance.h"

#include "dualsense/AdaptiveTriggerTranslation.h"
#include "dualsense/Apex6TriggerEffect.h"
#include "dualsense/EffectStrength.h"
#include "haptics/HapticProcessor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

// DualSense feedback -> four KP70 rumble motors. Mapping table and the reasons
// behind each number: docs/design/betop-feedback.md.
namespace asb::betop {
namespace {

using namespace std::chrono_literals;
using Clock = FeedbackTranslator::Clock;
using dualsense::DualSenseFeedback;
using dualsense::FeedbackKind;

// ---- Tuning knobs ----------------------------------------------------------
// DualSense strengths are 1..8; each maps linearly onto a motor-level band.
constexpr unsigned kResistanceBase = 16; // strength 1..8 -> 28..112 (steady, low to medium)
constexpr unsigned kResistanceStep = 12;
constexpr unsigned kVibrationBase = 40;  // strength 1..8 -> 60..200
constexpr unsigned kVibrationStep = 20;
constexpr unsigned kBurstBase = 150;     // strength 1..8 -> 150..255 (weapon break, bow release)
constexpr unsigned kBurstStep = 15;
constexpr unsigned kGallopLevel = 160;   // Galloping carries no strength field
constexpr auto kBurstHold = 60ms;        // full level, then a linear fade
constexpr auto kBurstRelease = 40ms;
// A rumble motor renders any carrier at or above this as a plain buzz.
constexpr unsigned kSteadyFromHz = 30;
// Slower carriers become on/off pulses, capped so that each on and off half is
// >= 33 ms and therefore seen by at least two 16 ms bridge writes.
constexpr unsigned kMaxPulseHz = 15;
constexpr unsigned kMinGallopBeatMs = 40;
constexpr double kGallopBeatSlots = 0.6; // beat length in eighths of a gallop cycle
constexpr unsigned kRestPosition = 8;    // below this the finger is treated as off the trigger
constexpr unsigned kRearmMargin = 4;
// Games clear and re-set trigger effects many times a second. A clear only
// takes effect if no effect replaces it within this hold.
constexpr auto kClearHold = 100ms;
constexpr double kHapticReleaseMs = 40.0; // audio envelope decay time constant

constexpr std::uint8_t kRightTriggerEnable = 0x04;
constexpr std::uint8_t kLeftTriggerEnable = 0x08;
constexpr unsigned kZoneCount = 10;

// ---- Effect plan: what one trigger motor should do -------------------------
enum class Kind : std::uint8_t { Off, Resistance, Vibration, Weapon, Bow, Gallop, Machine };

struct Plan {
    Kind kind = Kind::Off;
    std::array<std::uint8_t, kZoneCount> zones{}; // motor level per zone (Resistance, Vibration)
    unsigned start = 0;       // trigger position: weapon/bow start, rhythm range start
    unsigned end = 255;       // weapon break, bow release, rhythm range end (inclusive)
    unsigned level = 0;       // weapon burst, bow draw maximum, gallop beat, machine level A
    unsigned level2 = 0;      // bow release burst, machine level B
    unsigned frequencyHz = 0; // carrier (Vibration, Machine) or gallop cycle rate
    unsigned periodMs = 0;    // machine A/B cycle
    unsigned firstBeat = 0;   // gallop feet, in eighths of the cycle
    unsigned secondBeat = 0;

    bool operator==(const Plan&) const = default;
};

unsigned clampStrength(unsigned strength) noexcept { return std::clamp(strength, 1U, 8U); }
unsigned resistanceLevel(unsigned s) noexcept { return kResistanceBase + kResistanceStep * clampStrength(s); }
unsigned vibrationLevel(unsigned s) noexcept { return kVibrationBase + kVibrationStep * clampStrength(s); }
unsigned burstLevel(unsigned s) noexcept {
    return (std::min)(255U, kBurstBase + kBurstStep * (clampStrength(s) - 1U));
}
unsigned machineLevel(unsigned amplitude) noexcept { return amplitude == 0 ? 0 : vibrationLevel(amplitude); }
// Legacy force/amplitude fields are in "strength x step" units.
unsigned strengthFromUnits(unsigned value, unsigned step) noexcept {
    return clampStrength((value + step / 2U) / step);
}

// Same zone geometry as Apex6TriggerEffect: ten zones over the 0..255 axis.
unsigned zoneStart(unsigned zone) noexcept { return (std::min)(255U, (zone * 256U + 9U) / 10U); }
unsigned zoneEnd(unsigned zone) noexcept {
    return zone + 1U >= kZoneCount ? 255U : zoneStart(zone + 1U) - 1U;
}
unsigned zoneOf(unsigned position) noexcept { return (std::min)(kZoneCount - 1U, position * 10U / 256U); }
unsigned axisForStroke(unsigned stroke) noexcept { return (std::min)(255U, stroke * 255U / 192U); }

// Native zone effects pack ten 3-bit strengths into bytes 3..6 (0 = zone off).
std::array<std::uint8_t, kZoneCount> nativeZoneStrengths(const std::array<std::uint8_t, 11>& bytes) noexcept {
    const unsigned mask = bytes[1] | (static_cast<unsigned>(bytes[2]) << 8U);
    const std::uint32_t packed = bytes[3] | (static_cast<std::uint32_t>(bytes[4]) << 8U) |
                                 (static_cast<std::uint32_t>(bytes[5]) << 16U) |
                                 (static_cast<std::uint32_t>(bytes[6]) << 24U);
    std::array<std::uint8_t, kZoneCount> strengths{};
    for (unsigned zone = 0; zone < kZoneCount; ++zone) {
        if ((mask & (1U << zone)) != 0) {
            strengths[zone] = static_cast<std::uint8_t>(((packed >> (zone * 3U)) & 0x07U) + 1U);
        }
    }
    return strengths;
}

Plan zonePlan(Kind kind, const std::array<std::uint8_t, kZoneCount>& strengths,
              unsigned (*levelFor)(unsigned), unsigned frequencyHz = 0) noexcept {
    Plan plan;
    plan.kind = kind;
    plan.frequencyHz = frequencyHz;
    for (unsigned zone = 0; zone < kZoneCount; ++zone) {
        plan.zones[zone] = static_cast<std::uint8_t>(strengths[zone] == 0 ? 0 : levelFor(strengths[zone]));
    }
    return plan;
}

Plan fromZone(Kind kind, unsigned firstZone, unsigned strength,
              unsigned (*levelFor)(unsigned), unsigned frequencyHz = 0) noexcept {
    std::array<std::uint8_t, kZoneCount> strengths{};
    for (unsigned zone = firstZone; zone < kZoneCount; ++zone) {
        strengths[zone] = static_cast<std::uint8_t>(strength);
    }
    return zonePlan(kind, strengths, levelFor, frequencyHz);
}

Plan periodicPlan(const dualsense::PeriodicEmulation& periodic) noexcept {
    Plan plan;
    plan.start = zoneStart(periodic.firstZone);
    plan.end = zoneEnd(periodic.lastZone);
    plan.frequencyHz = periodic.frequency;
    if (periodic.kind == dualsense::PeriodicEmulation::Kind::Galloping) {
        plan.kind = Kind::Gallop;
        plan.level = kGallopLevel;
        plan.firstBeat = periodic.firstFoot;
        plan.secondBeat = periodic.secondFoot;
    } else {
        plan.kind = Kind::Machine;
        plan.level = machineLevel(periodic.amplitudeA);
        plan.level2 = machineLevel(periodic.amplitudeB);
        plan.periodMs = periodic.periodTenths * 100U;
    }
    return plan;
}

// Simple/limited modes (0x01, 0x02, 0x06, 0x11, 0x12) and periodic effects the
// rhythm parser rejects, as translated by translateAdaptiveTrigger.
Plan legacyPlan(const ForceTriggerCommand& command) noexcept {
    const auto& p = command.params;
    const unsigned start = axisForStroke(p[0]);
    switch (command.mode) {
    case TriggerMode::Race:
        if (p[1] == 0) return {};
        return fromZone(Kind::Resistance, zoneOf(start), strengthFromUnits(p[1], 8), resistanceLevel);
    case TriggerMode::SniperBreak: {
        if (p[2] == 0) return {};
        Plan plan;
        plan.kind = Kind::Weapon;
        plan.start = start;
        plan.end = (std::max)(start + 1U, axisForStroke(static_cast<unsigned>(p[0]) + p[1]));
        plan.level = burstLevel(strengthFromUnits(p[2], 8));
        return plan;
    }
    case TriggerMode::RecoilRattle:
    case TriggerMode::Vibration:
        if (p[2] == 0 || p[3] == 0) return {};
        return fromZone(Kind::Vibration, zoneOf(start), strengthFromUnits(p[2], 10), vibrationLevel, p[3]);
    default:
        return {};
    }
}

// Unsupported or malformed effects decode to Off: an unknown effect stays silent
// rather than buzzing at a level nobody asked for.
Plan decodePlan(TriggerSide side, const std::array<std::uint8_t, 11>& bytes) noexcept {
    if (bytes[0] == 0x23 || bytes[0] == 0x27) {
        if (const auto periodic = dualsense::describePeriodicEmulation(bytes)) return periodicPlan(*periodic);
    }
    const auto decoded = dualsense::decodeApex6TriggerEffect(side, bytes, 0);
    if (!decoded) return {};
    using Type = dualsense::Apex6TriggerType;
    switch (decoded->type) {
    case Type::Feedback:
        return zonePlan(Kind::Resistance, decoded->zoneStrengths, resistanceLevel);
    case Type::Vibration:
    case Type::Rhythm: // only 0x26 below 31 Hz reaches here; APEX turns it into a pulse train
        if (bytes[0] != 0x26 || bytes[9] == 0) return {};
        return zonePlan(Kind::Vibration, nativeZoneStrengths(bytes), vibrationLevel, bytes[9]);
    case Type::Weapon: {
        Plan plan;
        plan.kind = Kind::Weapon;
        plan.start = zoneStart(decoded->startZone);
        plan.end = zoneStart(decoded->endZone);
        plan.level = burstLevel(decoded->strength);
        return plan;
    }
    case Type::Bow: {
        Plan plan;
        plan.kind = Kind::Bow;
        plan.start = zoneStart(decoded->startZone);
        plan.end = zoneStart(decoded->endZone);
        plan.level = resistanceLevel(decoded->strength);
        plan.level2 = burstLevel(decoded->snapStrength);
        return plan;
    }
    case Type::Legacy:
        return legacyPlan(decoded->legacy);
    case Type::Off:
    case Type::Impact:
        break;
    }
    return {};
}

// ---- Rendering helpers -----------------------------------------------------

// Level at a trigger position, blending linearly from each zone's centre to
// its edges so that steps between zones are felt as ramps (Apex6 zoneLevel).
unsigned zoneLevel(const std::array<std::uint8_t, kZoneCount>& levels, unsigned position) noexcept {
    const double coordinate = static_cast<double>(position) * 10.0 / 256.0;
    const unsigned zone = zoneOf(position);
    const double level = levels[zone];
    if (level == 0.0) return 0;
    const double offset = coordinate - (static_cast<double>(zone) + 0.5);
    if ((offset < 0.0 && zone == 0) || (offset >= 0.0 && zone + 1U == kZoneCount)) {
        return static_cast<unsigned>(level);
    }
    const double neighbour = levels[offset < 0.0 ? zone - 1U : zone + 1U];
    const double edge = neighbour > 0.0 ? (level + neighbour) / 2.0 : 0.0;
    return static_cast<unsigned>(std::lround(level + (edge - level) * std::abs(offset) / 0.5));
}

std::uint64_t elapsedMs(Clock::time_point since, Clock::time_point now) noexcept {
    if (now <= since) return 0;
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - since).count());
}

unsigned carrier(unsigned amplitude, unsigned frequencyHz, std::uint64_t ms) noexcept {
    if (amplitude == 0 || frequencyHz == 0 || frequencyHz >= kSteadyFromHz) return amplitude;
    const unsigned period = 1000U / (std::min)(frequencyHz, kMaxPulseHz);
    return ms % period < period / 2U ? amplitude : 0U;
}

bool gallopBeat(const Plan& plan, std::uint64_t ms) noexcept {
    const unsigned cycle = 1000U / (std::max)(plan.frequencyHz, 1U);
    const double slot = cycle / 8.0;
    const unsigned beat = (std::max)(kMinGallopBeatMs, static_cast<unsigned>(slot * kGallopBeatSlots));
    const auto phase = static_cast<unsigned>(ms % cycle);
    const auto onBeat = [&](unsigned foot) {
        const auto offset = static_cast<unsigned>(foot * slot);
        return (phase + cycle - offset) % cycle < beat;
    };
    return onBeat(plan.firstBeat) || onBeat(plan.secondBeat);
}

struct Side {
    Plan plan;
    Clock::time_point since{}; // when the plan took effect; rhythms are phased from here
    std::optional<Clock::time_point> clearAt;
    unsigned position = 0;
    bool armed = true;
    unsigned pendingBurst = 0; // set by a crossing, started by the next tick
    unsigned burst = 0;
    Clock::time_point burstStart{};

    void expireClear(Clock::time_point now) noexcept {
        if (clearAt && now >= *clearAt) {
            plan = {};
            clearAt.reset();
        }
    }

    void apply(const Plan& next, Clock::time_point now) noexcept {
        expireClear(now);
        if (next.kind == Kind::Off) {
            if (plan.kind != Kind::Off && !clearAt) clearAt = now + kClearHold;
            return;
        }
        clearAt.reset();
        if (next == plan) return; // a re-set keeps rhythm phase and bursts running
        plan = next;
        since = now;
    }

    // Weapon/Bow break detection runs on every position sample, so a fast pull
    // between two ticks still fires. Bursts are owned here, not by the plan, so
    // a clear or re-set never cuts one short.
    void move(unsigned next) noexcept {
        if (next <= (std::max)(plan.start + kRearmMargin, kRestPosition)) armed = true;
        const bool breaks = plan.kind == Kind::Weapon || plan.kind == Kind::Bow;
        if (breaks && armed && position < plan.end && next >= plan.end) {
            armed = false;
            pendingBurst = plan.kind == Kind::Weapon ? plan.level : plan.level2;
        }
        position = next;
    }

    unsigned burstLevelAt(Clock::time_point now) noexcept {
        if (burst == 0) return 0;
        const auto age = now - burstStart;
        if (age < kBurstHold) return burst;
        if (age < kBurstHold + kBurstRelease) {
            const auto left = std::chrono::duration<double>(kBurstHold + kBurstRelease - age);
            return static_cast<unsigned>(std::lround(burst * left / kBurstRelease));
        }
        burst = 0;
        return 0;
    }

    unsigned render(Clock::time_point now) noexcept {
        expireClear(now);
        if (pendingBurst != 0) {
            burst = pendingBurst;
            burstStart = now;
            pendingBurst = 0;
        }
        const auto ms = elapsedMs(since, now);
        const bool inRange = position >= plan.start && position <= plan.end;
        unsigned level = 0;
        switch (plan.kind) {
        case Kind::Off:
        case Kind::Weapon:
            break;
        case Kind::Resistance:
            if (position >= kRestPosition) level = zoneLevel(plan.zones, position);
            break;
        case Kind::Vibration:
            level = carrier(zoneLevel(plan.zones, position), plan.frequencyHz, ms);
            break;
        case Kind::Bow:
            if (armed && position >= plan.start && position < plan.end) {
                level = plan.level * (position - plan.start) / (plan.end - plan.start);
            }
            break;
        case Kind::Gallop:
            if (inRange && gallopBeat(plan, ms)) level = plan.level;
            break;
        case Kind::Machine:
            if (inRange && plan.periodMs != 0) {
                const bool first = ms % plan.periodMs < plan.periodMs / 2U;
                level = carrier(first ? plan.level : plan.level2, plan.frequencyHz, ms);
            }
            break;
        }
        return (std::min)(255U, (std::max)(level, burstLevelAt(now)));
    }
};

// KP70C: the 0x56 effect of one trigger, with the same clear hold as the motor plans.
struct ResistanceSlot {
    ResistanceEffect effect;
    std::optional<Clock::time_point> clearAt;

    void expire(Clock::time_point now) noexcept {
        if (clearAt && now >= *clearAt) {
            effect = {};
            clearAt.reset();
        }
    }

    void apply(const ResistanceEffect& next, Clock::time_point now) noexcept {
        expire(now);
        if (next.type == ResistanceType::None) {
            if (effect.type != ResistanceType::None && !clearAt) clearAt = now + kClearHold;
            return;
        }
        clearAt.reset();
        effect = next;
    }

    ResistanceEffect current(Clock::time_point now) noexcept {
        expire(now);
        return effect;
    }
};

// Instant attack, exponential release, continuous across report gaps.
struct Envelope {
    double level = 0.0;
    Clock::time_point at{};

    [[nodiscard]] double valueAt(Clock::time_point now) const noexcept {
        if (level <= 0.0 || now <= at) return level;
        const double ms = std::chrono::duration<double, std::milli>(now - at).count();
        return level * std::exp(-ms / kHapticReleaseMs);
    }

    void push(std::uint8_t target, Clock::time_point now) noexcept {
        level = (std::max)(valueAt(now), static_cast<double>(target));
        at = now;
    }
};

std::uint8_t toLevel(double value) noexcept {
    return static_cast<std::uint8_t>(std::clamp<long>(std::lround(value), 0, 255));
}

haptics::HapticConfig hapticConfigFor(const TranslatorSettings& settings) noexcept {
    haptics::HapticConfig config;
    config.activationThreshold = static_cast<double>((std::min)(settings.hapticThresholdPercent, 95U)) / 100.0;
    return config;
}

} // namespace

struct FeedbackTranslator::State {
    explicit State(TranslatorSettings value)
        : settings(value), haptics(hapticConfigFor(value)) {}

    TranslatorSettings settings;
    haptics::HapticProcessor haptics;
    std::uint8_t rumbleLeft = 0;
    std::uint8_t rumbleRight = 0;
    Envelope audioLeft;
    Envelope audioRight;
    Side left;
    Side right;
    ResistanceSlot leftResistance;
    ResistanceSlot rightResistance;
};

FeedbackTranslator::FeedbackTranslator(TranslatorSettings settings)
    : state_(std::make_unique<State>(settings)) {}

FeedbackTranslator::~FeedbackTranslator() = default;

void FeedbackTranslator::onFeedback(const dualsense::DualSenseFeedback& feedback,
                                    Clock::time_point now) {
    auto& s = *state_;
    if (feedback.kind == FeedbackKind::AudioHaptics) {
        const auto levels = s.haptics.process(feedback);
        s.audioLeft.push(levels.lowFrequency, now);
        s.audioRight.push(levels.highFrequency, now);
        return;
    }
    if (feedback.kind != FeedbackKind::HidOutput) return; // PCM waveforms: no voice coil to play them
    if (feedback.requestsRumbleUpdate()) {
        s.rumbleLeft = feedback.rumbleLeft;
        s.rumbleRight = feedback.rumbleRight;
    }
    const bool leftSet = (feedback.enableBits1 & kLeftTriggerEnable) != 0;
    const bool rightSet = (feedback.enableBits1 & kRightTriggerEnable) != 0;
    if (s.settings.triggerResistance) {
        if (leftSet) s.leftResistance.apply(resistanceFor(TriggerSide::Left, feedback.leftTriggerEffect), now);
        if (rightSet) s.rightResistance.apply(resistanceFor(TriggerSide::Right, feedback.rightTriggerEffect), now);
        return;
    }
    if (leftSet) s.left.apply(decodePlan(TriggerSide::Left, feedback.leftTriggerEffect), now);
    if (rightSet) s.right.apply(decodePlan(TriggerSide::Right, feedback.rightTriggerEffect), now);
}

void FeedbackTranslator::onTriggerPositions(std::uint8_t left, std::uint8_t right) {
    state_->left.move(left);
    state_->right.move(right);
}

MotorFrame FeedbackTranslator::tick(Clock::time_point now) {
    auto& s = *state_;
    MotorFrame frame;
    if (s.settings.routeRumble) {
        const auto grip = [&](std::uint8_t rumble, const Envelope& audio) {
            const auto mixed = (std::max)(rumble, toLevel(audio.valueAt(now)));
            return dualsense::scaleRumbleStrength(mixed, s.settings.vibrationStrengthPercent);
        };
        frame.gripLeft = grip(s.rumbleLeft, s.audioLeft);
        frame.gripRight = grip(s.rumbleRight, s.audioRight);
    }
    const unsigned triggerPercent = s.settings.triggerStrengthPercent;
    const auto trigger = [&](Side& side) {
        return dualsense::scaleRumbleStrength(static_cast<std::uint8_t>(side.render(now)), triggerPercent);
    };
    frame.triggerLeft = trigger(s.left);
    frame.triggerRight = trigger(s.right);
    return frame;
}

ResistancePair FeedbackTranslator::resistance(Clock::time_point now) {
    auto& s = *state_;
    if (!s.settings.triggerResistance) return {};
    const unsigned percent = s.settings.triggerStrengthPercent;
    return {scaleResistance(s.leftResistance.current(now), percent),
            scaleResistance(s.rightResistance.current(now), percent)};
}

void FeedbackTranslator::reset() {
    *state_ = State(state_->settings);
}

} // namespace asb::betop
