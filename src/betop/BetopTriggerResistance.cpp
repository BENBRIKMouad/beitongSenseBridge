#include "betop/BetopTriggerResistance.h"

#include "dualsense/AdaptiveTriggerTranslation.h"
#include "dualsense/Apex6TriggerEffect.h"

#include <algorithm>
#include <cmath>

namespace asb::betop {
namespace {

// Betop's own preset shapes (kp70c.js config_adapt_mt): the Vibration preset starts with force 5,
// Machine Gun with force 1.
constexpr std::uint8_t kVibrationStartForce = 5;
constexpr std::uint8_t kRhythmStartForce = 1;
constexpr std::uint8_t kGallopStrength = 50;  // Galloping carries no strength field
constexpr unsigned kZoneCount = 10;
constexpr unsigned kHzOffset = 3;             // measured: freq f plays at about f + 3 Hz
constexpr unsigned kLegacyFullStroke = 192;   // legacy positions are 0..192 (Space Station travel)

std::uint8_t clampPercent(long value, long lowest) noexcept {
    return static_cast<std::uint8_t>(std::clamp<long>(value, lowest, kResistanceMaximum));
}

// DualSense strength 1..8 onto Betop's 1..100 slider.
std::uint8_t strengthPercent(unsigned strength) noexcept {
    const unsigned s = std::clamp(strength, 1U, 8U);
    return clampPercent(std::lround(s * 100.0 / 8.0), 1);
}

// Zone z covers the z-th tenth of the travel.
std::uint8_t zonePercent(unsigned zone) noexcept { return clampPercent(static_cast<long>(zone) * 10, 0); }

std::uint8_t strokePercent(unsigned stroke) noexcept {
    return clampPercent(std::lround(stroke * 100.0 / kLegacyFullStroke), 0);
}

// Legacy force/amplitude fields are in "strength x step" units.
unsigned strengthFromUnits(unsigned value, unsigned step) noexcept {
    return std::clamp((value + step / 2U) / step, 1U, 8U);
}

ResistanceEffect race(std::uint8_t start, std::uint8_t strength) noexcept {
    ResistanceEffect e;
    e.type = ResistanceType::Race;
    e.start = start;
    e.strength = strength;
    return e;
}

ResistanceEffect shot(std::uint8_t start, std::uint8_t strength, long rangePercent) noexcept {
    ResistanceEffect e;
    e.type = ResistanceType::Shot;
    e.start = start;
    e.strength = strength;
    e.range = clampPercent(rangePercent, 0);
    return e;
}

ResistanceEffect gun(std::uint8_t start, std::uint8_t strength, std::uint8_t startForce, unsigned hz) noexcept {
    if (hz == 0) return {};
    ResistanceEffect e;
    e.type = ResistanceType::Gun;
    e.start = start;
    e.strength = strength;
    e.startStrength = startForce;
    e.frequency = frequencyForHz(hz);
    return e;
}

// 0x26 Vibration: ten 3-bit zone strengths in bytes 3..6 and the frequency in byte 9. Read directly:
// below 31 Hz the APEX decoder turns it into a pulse train and drops the zone strengths.
ResistanceEffect nativeVibration(const std::array<std::uint8_t, 11>& bytes) noexcept {
    const unsigned mask = bytes[1] | (static_cast<unsigned>(bytes[2]) << 8U);
    if (mask == 0 || (mask & ~0x03FFU) != 0 || bytes[9] == 0) return {};
    const std::uint32_t packed = bytes[3] | (static_cast<std::uint32_t>(bytes[4]) << 8U) |
                                 (static_cast<std::uint32_t>(bytes[5]) << 16U) |
                                 (static_cast<std::uint32_t>(bytes[6]) << 24U);
    unsigned first = kZoneCount;
    unsigned strongest = 0;
    for (unsigned zone = 0; zone < kZoneCount; ++zone) {
        if ((mask & (1U << zone)) == 0) continue;
        first = (std::min)(first, zone);
        strongest = (std::max)(strongest, ((packed >> (zone * 3U)) & 0x07U) + 1U);
    }
    return gun(zonePercent(first), strengthPercent(strongest), kVibrationStartForce, bytes[9]);
}

ResistanceEffect periodic(const dualsense::PeriodicEmulation& p) noexcept {
    const auto start = zonePercent(p.firstZone);
    if (p.kind == dualsense::PeriodicEmulation::Kind::Galloping) {
        return gun(start, kGallopStrength, kRhythmStartForce, 2U * p.frequency);  // two beats per cycle
    }
    const unsigned amplitude = (std::max)(p.amplitudeA, p.amplitudeB);  // 0..7
    if (amplitude == 0) return {};
    return gun(start, clampPercent(std::lround(amplitude * 100.0 / 7.0), 1), kRhythmStartForce, p.frequency);
}

// Simple/limited modes (0x01, 0x02, 0x06, 0x11, 0x12) and rejected rhythms, as translateAdaptiveTrigger
// gives them: params are [start stroke, force] (Race), [start, travel, force] (break), [start, ?, amplitude,
// frequency] (vibration).
ResistanceEffect legacy(const ForceTriggerCommand& command) noexcept {
    const auto& p = command.params;
    switch (command.mode) {
    case TriggerMode::Race:
        if (p[1] == 0) return {};
        return race(strokePercent(p[0]), strengthPercent(strengthFromUnits(p[1], 8)));
    case TriggerMode::SniperBreak: {
        if (p[2] == 0) return {};
        const auto start = strokePercent(p[0]);
        return shot(start, strengthPercent(strengthFromUnits(p[2], 8)),
                    static_cast<long>(strokePercent(static_cast<unsigned>(p[0]) + p[1])) - start);
    }
    case TriggerMode::RecoilRattle:
    case TriggerMode::Vibration:
        if (p[2] == 0 || p[3] == 0) return {};
        return gun(strokePercent(p[0]), strengthPercent(strengthFromUnits(p[2], 10)), kVibrationStartForce, p[3]);
    default:
        return {};
    }
}

} // namespace

std::uint8_t frequencyForHz(unsigned hz) noexcept {
    if (hz == 0) return 0;
    return clampPercent(static_cast<long>(hz) - static_cast<long>(kHzOffset), 1);
}

ResistanceEffect scaleResistance(ResistanceEffect effect, unsigned percent) noexcept {
    if (effect.type == ResistanceType::None) return effect;
    if (percent == 0) return {};
    effect.strength = clampPercent(std::lround(effect.strength * (percent / 100.0)), 1);
    return effect;
}

ResistanceEffect resistanceFor(TriggerSide side, const std::array<std::uint8_t, 11>& bytes) noexcept {
    if (bytes[0] == 0x26) return nativeVibration(bytes);
    if (bytes[0] == 0x23 || bytes[0] == 0x27) {
        if (const auto rhythm = dualsense::describePeriodicEmulation(bytes)) return periodic(*rhythm);
    }
    const auto decoded = dualsense::decodeApex6TriggerEffect(side, bytes, 0);
    if (!decoded) return {};
    using Type = dualsense::Apex6TriggerType;
    switch (decoded->type) {
    case Type::Feedback: {
        unsigned first = kZoneCount;
        unsigned strongest = 0;
        for (unsigned zone = 0; zone < kZoneCount; ++zone) {
            if (decoded->zoneStrengths[zone] == 0) continue;
            first = (std::min)(first, zone);
            strongest = (std::max)(strongest, static_cast<unsigned>(decoded->zoneStrengths[zone]));
        }
        if (strongest == 0) return {};
        return race(zonePercent(first), strengthPercent(strongest));
    }
    case Type::Weapon:
    case Type::Bow: {
        const auto start = zonePercent(decoded->startZone);
        return shot(start, strengthPercent(decoded->strength),
                    static_cast<long>(zonePercent(decoded->endZone)) - start);
    }
    case Type::Legacy:
        return legacy(decoded->legacy);
    case Type::Off:
    case Type::Vibration:  // 0x26 is read above
    case Type::Rhythm:     // only from 0x23/0x27, handled above
    case Type::Impact:
        break;
    }
    return {};
}

} // namespace asb::betop
