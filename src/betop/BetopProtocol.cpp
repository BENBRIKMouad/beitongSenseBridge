#include "betop/BetopProtocol.h"

#include <algorithm>

namespace asb::betop {

const ModelInfo* findModel(std::uint16_t vid, std::uint16_t pid) noexcept {
    if (vid != kVendorId) return nullptr;
    for (const auto& m : kModels) {
        if (m.pid == pid) return &m;
    }
    return nullptr;
}

namespace {

std::optional<Packet> encode(Command command, std::span<const std::uint8_t> payload,
                             std::size_t explicitTrailingZeros, std::size_t frameLength) {
    const auto opcode = static_cast<std::uint8_t>(command);
    if (isForbidden(opcode) || !isAllowed(opcode)) return std::nullopt;
    const std::size_t meaningful = 2 + payload.size() + explicitTrailingZeros;
    if (frameLength > kMaxFrameLength || meaningful > frameLength) return std::nullopt;

    Packet p;
    p.bytes[0] = kReportId;
    p.bytes[1] = opcode;
    std::copy(payload.begin(), payload.end(), p.bytes.begin() + 2);
    p.frameLength = frameLength;
    p.meaningfulLength = meaningful;
    return p;
}

bool inRange(std::uint8_t value, std::uint8_t lowest) noexcept {
    return value >= lowest && value <= kResistanceMaximum;
}

}  // namespace

std::optional<Packet> buildPacket(Command command, std::span<const std::uint8_t> payload,
                                  std::size_t explicitTrailingZeros, std::size_t frameLength) {
    if (isTypedOnly(command)) return std::nullopt;
    return encode(command, payload, explicitTrailingZeros, frameLength);
}

bool isValidResistance(const ResistanceEffect& e) noexcept {
    switch (e.type) {
    case ResistanceType::None:
        return e == ResistanceEffect{};
    case ResistanceType::Race:
        return inRange(e.start, 0) && inRange(e.strength, 1) && e.startStrength == 0 && e.frequency == 0 &&
               e.range == 0;
    case ResistanceType::Gun:
        return inRange(e.start, 0) && inRange(e.strength, 1) && inRange(e.startStrength, 0) &&
               inRange(e.frequency, 0) && e.range == 0;
    case ResistanceType::Shot:
        return inRange(e.start, 0) && inRange(e.strength, 1) && inRange(e.range, 0) && e.startStrength == 0 &&
               e.frequency == 0;
    }
    return false;  // Follow, Multiple, anything else
}

std::optional<Packet> setTriggerEffect(ResistanceSide side, const ResistanceEffect& effect,
                                       std::size_t frameLength) {
    if (side != ResistanceSide::Left && side != ResistanceSide::Right) return std::nullopt;
    if (!isValidResistance(effect)) return std::nullopt;
    std::array<std::uint8_t, 8> payload{static_cast<std::uint8_t>(side), static_cast<std::uint8_t>(effect.type)};
    if (effect.type != ResistanceType::None) {
        payload[2] = effect.start;
        payload[3] = effect.strength;
    }
    if (effect.type == ResistanceType::Gun) {
        payload[4] = effect.startStrength;
        payload[5] = effect.frequency;
    } else if (effect.type == ResistanceType::Shot) {
        payload[4] = effect.range;
    }
    return encode(Command::SetTriggerEffect, payload, 0, frameLength);
}

std::optional<Packet> setVibrate(std::uint8_t gripL, std::uint8_t gripR, std::uint8_t trigL,
                                 std::uint8_t trigR, Family variant, std::size_t frameLength) {
    const std::array<std::uint8_t, 4> payload{gripL, gripR, trigL, trigR};
    return buildPacket(Command::SetVibrate, payload, variant == Family::Kp70c ? 8 : 0,
                       frameLength);
}

std::optional<Packet> ping(std::size_t frameLength) {
    // byte 3 = CONFIG_APP_CHANNEL(1) << 4
    static constexpr std::array<std::uint8_t, 2> payload{0x00, 0x10};
    return buildPacket(Command::Ping, payload, 0, frameLength);
}
std::optional<Packet> funcReset(std::size_t frameLength) {
    return buildPacket(Command::FuncReset, {}, 0, frameLength);
}
std::optional<Packet> getBaseInfo(std::size_t frameLength) {
    return buildPacket(Command::GetBaseInfo, {}, 0, frameLength);
}
std::optional<Packet> getFwInfo(std::size_t frameLength) {
    return buildPacket(Command::GetFwInfo, {}, 0, frameLength);
}
std::optional<Packet> getRemoteInfo(std::size_t frameLength) {
    return buildPacket(Command::GetRemoteInfo, {}, 0, frameLength);
}
std::optional<Packet> getKeyEvent(std::size_t frameLength) {
    return buildPacket(Command::GetKeyEvent, {}, 0, frameLength);
}

namespace {

bool header(std::span<const std::uint8_t> raw, std::uint8_t cmd, std::size_t minSize) noexcept {
    return raw.size() >= minSize && raw[0] == kReportId && raw[1] == cmd;
}

std::uint16_t u16(std::span<const std::uint8_t> raw, std::size_t i) noexcept {
    return static_cast<std::uint16_t>(raw[i] | (raw[i + 1] << 8));
}

KeyBlock keyBlock(std::span<const std::uint8_t> b, std::size_t buttonBytes) noexcept {
    KeyBlock k{b[0], b[1], b[2], b[3], b[4], b[5], {0, 0, 0, 0}};
    for (std::size_t i = 0; i < buttonBytes; ++i) k.buttons[i] = b[6 + i];
    return k;
}

}  // namespace

std::optional<PingReply> decodePingReply(std::span<const std::uint8_t> raw) noexcept {
    if (raw.size() < 5 || raw[0] != kReportId ||
        (raw[1] != static_cast<std::uint8_t>(Command::Ping) && raw[1] != 0x11)) {
        return std::nullopt;
    }
    return PingReply{static_cast<std::uint8_t>(raw[2] & 0x0F), static_cast<std::uint8_t>(raw[2] >> 4),
                     static_cast<std::uint8_t>(raw[3] & 0x0F), static_cast<std::uint8_t>(raw[3] >> 4),
                     static_cast<std::uint8_t>(raw[4] & 0x0F), static_cast<std::uint8_t>(raw[4] >> 4)};
}

std::optional<BaseInfo> decodeBaseInfo(std::span<const std::uint8_t> raw) noexcept {
    if (!header(raw, static_cast<std::uint8_t>(Command::GetBaseInfo), 11)) return std::nullopt;
    BaseInfo r{};
    r.batLevel = raw[2];
    r.chargeState = raw[4] & 0x0F;
    r.panelRaw = u16(raw, 7);
    r.panel = static_cast<std::uint16_t>((r.panelRaw + 175) / 350 + 1);
    r.panelMask = u16(raw, 9);
    return r;
}

std::optional<FwInfo> decodeFwInfo(std::span<const std::uint8_t> raw) noexcept {
    if (!header(raw, static_cast<std::uint8_t>(Command::GetFwInfo), 6)) return std::nullopt;
    return FwInfo{raw[2], raw[3], raw[4], raw[5]};
}

std::optional<RemoteInfo> decodeRemoteInfo(std::span<const std::uint8_t> raw) noexcept {
    if (!header(raw, static_cast<std::uint8_t>(Command::GetRemoteInfo), 5)) return std::nullopt;
    return RemoteInfo{raw[2], raw[3], raw[4]};
}

std::optional<KeyEvent> decodeKeyEvent(std::span<const std::uint8_t> raw) noexcept {
    if (!header(raw, static_cast<std::uint8_t>(Command::GetKeyEvent), 21)) return std::nullopt;
    return KeyEvent{keyBlock(raw.subspan(2, 10), 4), keyBlock(raw.subspan(12, 9), 3)};
}

}  // namespace asb::betop
