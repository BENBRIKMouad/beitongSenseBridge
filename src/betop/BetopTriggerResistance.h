#pragma once

// DualSense adaptive-trigger effect -> KP70C live trigger effect (0x56).
// Mapping and the reasons for each number: docs/design/betop-trigger-resistance.md.
// Pure: no I/O, no time.

#include "betop/BetopProtocol.h"
#include "core/TriggerEffect.h"

#include <array>
#include <cstdint>

namespace asb::betop {

// The 0x56 effect for one DualSense trigger effect (11 bytes from the output report).
// Off, reset, unknown and malformed effects give None: silence beats a guess.
// Always passes isValidResistance().
[[nodiscard]] ResistanceEffect resistanceFor(TriggerSide side, const std::array<std::uint8_t, 11>& effect) noexcept;

// Gun's freq for a DualSense frequency in Hz. Measured on the KP70C (2026-12-19): freq f plays at about
// f + 3 Hz, so freq = Hz - 3, clamped to 1..100. 0 Hz gives 0.
[[nodiscard]] std::uint8_t frequencyForHz(unsigned hz) noexcept;

// The user's trigger strength (0..200 %) applied to `strength` only, clamped to 1..100.
// 0 % gives None. Positions, start force, frequency and break travel are left alone.
[[nodiscard]] ResistanceEffect scaleResistance(ResistanceEffect effect, unsigned percent) noexcept;

} // namespace asb::betop
