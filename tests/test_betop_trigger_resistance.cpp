#ifdef NDEBUG
#undef NDEBUG
#endif

// DualSense trigger effect -> KP70C 0x56 resistance (docs/design/betop-trigger-resistance.md).

#include "betop/BetopTriggerResistance.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

using asb::TriggerSide;
using asb::betop::ResistanceEffect;
using asb::betop::ResistanceType;
using asb::betop::frequencyForHz;
using asb::betop::isValidResistance;
using asb::betop::resistanceFor;
using asb::betop::scaleResistance;
using Effect = std::array<std::uint8_t, 11>;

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
    for (unsigned index = 0; index < 4; ++index) bytes[3 + index] = static_cast<std::uint8_t>(packed >> (index * 8U));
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
Effect gallop(unsigned firstZone, unsigned lastZone, unsigned firstFoot, unsigned secondFoot, std::uint8_t frequency) {
    unsigned mask = 0;
    for (unsigned zone = firstZone; zone <= lastZone; ++zone) mask |= 1U << zone;
    return {0x23, static_cast<std::uint8_t>(mask), static_cast<std::uint8_t>(mask >> 8U),
            static_cast<std::uint8_t>((firstFoot << 3U) | secondFoot), frequency};
}
Effect machine(unsigned amplitudeA, unsigned amplitudeB, std::uint8_t frequency, std::uint8_t periodTenths) {
    return {0x27, 0xFF, 0x03, static_cast<std::uint8_t>(amplitudeA | (amplitudeB << 3U)), frequency, periodTenths};
}

ResistanceEffect make(ResistanceType type, std::uint8_t start, std::uint8_t strength, std::uint8_t startStrength = 0,
                      std::uint8_t frequency = 0, std::uint8_t range = 0) {
    ResistanceEffect e;
    e.type = type;
    e.start = start;
    e.strength = strength;
    e.startStrength = startStrength;
    e.frequency = frequency;
    e.range = range;
    return e;
}

void expect(const Effect& effect, const ResistanceEffect& want, const char* what) {
    const auto got = resistanceFor(TriggerSide::Right, effect);
    if (!(got == want)) {
        std::fprintf(stderr, "%s: got type %u start %u strength %u startStrength %u freq %u range %u\n", what,
                     static_cast<unsigned>(got.type), got.start, got.strength, got.startStrength, got.frequency,
                     got.range);
        assert(false);
    }
    assert(isValidResistance(got));
}

void offAndUnknownAreNone() {
    expect(Effect{}, ResistanceEffect{}, "off");
    expect(Effect{0x05}, ResistanceEffect{}, "reset");
    expect(zoned(0x21, {}), ResistanceEffect{}, "empty zone mask");
    expect(Effect{0x21, 0xFF, 0xFF}, ResistanceEffect{}, "mask past zone 9 (malformed)");
    expect(Effect{0x7E, 1, 2, 3}, ResistanceEffect{}, "unknown mode");
    expect(zoned(0x26, uniform(5), 0), ResistanceEffect{}, "vibration at 0 Hz");
}

void feedbackIsRace() {
    // Strength 1..8 -> 13..100; start = first active zone's position on the 0..100 scale.
    expect(zoned(0x21, uniform(8)), make(ResistanceType::Race, 0, 100), "full feedback");
    expect(zoned(0x21, uniform(4, 3)), make(ResistanceType::Race, 30, 50), "feedback from zone 3");
    expect(zoned(0x21, uniform(1, 9)), make(ResistanceType::Race, 90, 13), "weakest, last zone");
    // Multi-position: the strongest active zone sets the strength.
    expect(zoned(0x21, {0, 0, 2, 6, 3, 0, 0, 0, 0, 0}), make(ResistanceType::Race, 20, 75), "multi-position");
}

void weaponAndBowAreShot() {
    // start = start zone, range = end zone - start zone, both on the 0..100 scale.
    expect(weapon(2, 6, 8), make(ResistanceType::Shot, 20, 100, 0, 0, 40), "weapon");
    expect(weapon(4, 5, 3), make(ResistanceType::Shot, 40, 38, 0, 0, 10), "short weapon");
    expect(bow(1, 8, 5, 8), make(ResistanceType::Shot, 10, 63, 0, 0, 70), "bow uses the draw strength");
}

void vibrationIsGun() {
    // Betop's Vibration preset shape: start force 5; freq ~ Hz - 3.
    expect(zoned(0x26, uniform(8), 90), make(ResistanceType::Gun, 0, 100, 5, 87), "fast vibration buzzes");
    expect(zoned(0x26, uniform(4, 2), 10), make(ResistanceType::Gun, 20, 50, 5, 7), "slow vibration kicks");
    expect(zoned(0x26, uniform(2), 200), make(ResistanceType::Gun, 0, 25, 5, 100), "capped at 100");
}

void periodicIsGun() {
    // Machine: the stronger amplitude (0..7) and the carrier frequency; Machine Gun preset start force 1.
    expect(machine(1, 6, 100, 10), make(ResistanceType::Gun, 0, 86, 1, 97), "machine");
    expect(machine(7, 0, 20, 10), make(ResistanceType::Gun, 0, 100, 1, 17), "machine B silent");
    // Galloping: two beats per cycle, so twice the cycle rate; fixed intensity 50.
    expect(gallop(3, 9, 0, 4, 4), make(ResistanceType::Gun, 30, 50, 1, 5), "gallop 4 Hz -> 8 beats/s");
    // A machine the rhythm parser rejects (A == B) falls back to the legacy vibration translation.
    const auto fallback = resistanceFor(TriggerSide::Right, machine(3, 3, 40, 10));
    assert(fallback.type == ResistanceType::Gun || fallback.type == ResistanceType::None);
    assert(isValidResistance(fallback));
}

void legacyModes() {
    // Simple feedback 0x01: [start stroke, force]; Simple vibration 0x06: [freq, amplitude, start].
    const auto simpleFeedback = resistanceFor(TriggerSide::Left, Effect{0x01, 0, 0xFF});
    assert(simpleFeedback.type == ResistanceType::Race && isValidResistance(simpleFeedback));
    const auto simpleWeapon = resistanceFor(TriggerSide::Left, Effect{0x02, 0x40, 0xC0, 0xFF});
    assert(simpleWeapon.type == ResistanceType::Shot && isValidResistance(simpleWeapon));
    const auto simpleVibration = resistanceFor(TriggerSide::Left, Effect{0x06, 40, 0xFF, 0});
    assert(simpleVibration.type == ResistanceType::Gun && isValidResistance(simpleVibration));
}

void frequencyMapping() {
    // Measured 2026-12-19: freq f plays at about f + 3 Hz.
    assert(frequencyForHz(0) == 0);
    assert(frequencyForHz(1) == 1);
    assert(frequencyForHz(4) == 1);
    assert(frequencyForHz(14) == 11);
    assert(frequencyForHz(90) == 87);
    assert(frequencyForHz(103) == 100);
    assert(frequencyForHz(255) == 100);
}

void scaling() {
    const auto full = make(ResistanceType::Race, 30, 80);
    assert(scaleResistance(full, 100) == full);
    assert(scaleResistance(full, 50).strength == 40);
    assert(scaleResistance(full, 200).strength == 100);  // capped
    assert(scaleResistance(make(ResistanceType::Race, 0, 10), 1).strength == 1);  // never below 1
    assert(scaleResistance(full, 0) == ResistanceEffect{});  // 0 % silences the trigger
    assert(scaleResistance(ResistanceEffect{}, 150) == ResistanceEffect{});
    const auto gun = make(ResistanceType::Gun, 0, 60, 5, 40);
    const auto half = scaleResistance(gun, 50);
    assert(half.strength == 30 && half.startStrength == 5 && half.frequency == 40);  // only the strength scales
}

}  // namespace

int main() {
    offAndUnknownAreNone();
    feedbackIsRace();
    weaponAndBowAreShot();
    vibrationIsGun();
    periodicIsGun();
    legacyModes();
    frequencyMapping();
    scaling();
    std::puts("betop_trigger_resistance: all tests passed");
    return 0;
}
