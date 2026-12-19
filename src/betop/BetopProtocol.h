#pragma once

// Pure, device-free BEITONG (Betop) KP70 / KP70C vendor-HID protocol.
// Spec: docs/protocol/betop-kp70.md. Every opcode here is the wire byte
// (op | sub << 4). Wire details below the JS layer are "inferred" in the spec.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace asb::betop {

inline constexpr std::uint16_t kVendorId = 0x20BC;
inline constexpr std::uint8_t kReportId = 0x02;
// Inferred (RegisterDev2 report length); whether it includes the report ID is unknown.
inline constexpr std::size_t kDefaultFrameLength = 64;
inline constexpr std::size_t kMaxFrameLength = 128;

// ---- Models ---------------------------------------------------------------

enum class Family : std::uint8_t {
    Kp70,   // 0x16 vibrate is 6 bytes
    Kp70c,  // 0x16 vibrate carries 8 extra explicit zero bytes (14 bytes)
};

struct ModelInfo {
    std::uint16_t pid;
    std::string_view modelId;
    std::string_view retailName;  // ASCII translation of the Chinese retail name
    bool isDongle;
    Family family;
};

inline constexpr std::array<ModelInfo, 16> kModels{{
    {0x512F, "BTP-KP70A", "Kunpeng 70 AI Flagship (KP70)", false, Family::Kp70},
    {0x5130, "BTP-KP70A", "Kunpeng 70 AI Flagship (KP70)", true, Family::Kp70},
    {0x515F, "BTP-KP70B", "Kunpeng 70 AI Control Flagship", false, Family::Kp70},
    {0x5160, "BTP-KP70B", "Kunpeng 70 AI Control Flagship", true, Family::Kp70},
    {0x516D, "BTP-KP70A1", "Kunpeng 70 Year of the Horse Limited", false, Family::Kp70},
    {0x516E, "BTP-KP70A1", "Kunpeng 70 Year of the Horse Limited", true, Family::Kp70},
    {0x5173, "BTP-KP70C", "Kunpeng 70 6D Upgrade (KP706D)", false, Family::Kp70c},
    {0x5174, "BTP-KP70C", "Kunpeng 70 6D Upgrade (KP706D)", true, Family::Kp70c},
    {0x518A, "BTP-KP70C1", "Kunpeng 70 6D Neverness to Everness edition 1", false, Family::Kp70c},
    {0x518B, "BTP-KP70C1", "Kunpeng 70 6D Neverness to Everness edition 1", true, Family::Kp70c},
    {0x518C, "BTP-KP70C2", "Kunpeng 70 6D Neverness to Everness edition 2", false, Family::Kp70c},
    {0x518D, "BTP-KP70C2", "Kunpeng 70 6D Neverness to Everness edition 2", true, Family::Kp70c},
    {0x519B, "BTP-KP70C3", "Kunpeng 70 6D Neverness to Everness edition 3", false, Family::Kp70c},
    {0x519C, "BTP-KP70C3", "Kunpeng 70 6D Neverness to Everness edition 3", true, Family::Kp70c},
    {0x519D, "BTP-KP70C4", "Kunpeng 70 6D Neverness to Everness edition 4", false, Family::Kp70c},
    {0x519E, "BTP-KP70C4", "Kunpeng 70 6D Neverness to Everness edition 4", true, Family::Kp70c},
}};

// nullptr unless vid is 0x20BC and pid is in kModels.
[[nodiscard]] const ModelInfo* findModel(std::uint16_t vid, std::uint16_t pid) noexcept;
[[nodiscard]] inline const ModelInfo* findModel(std::uint16_t pid) noexcept {
    return findModel(kVendorId, pid);
}

// ---- Safety ---------------------------------------------------------------

// Flash saves, config reload, firmware restore, MAC read/write (same opcode),
// every profile write, firmware-update handshake/tunnel and macro recording.
// Never encodable. Mirrors forbidden_opcodes in tests/data/betop_golden.json.
inline constexpr std::array<std::uint8_t, 13> kForbiddenOpcodes{
    0x13, 0x23, 0x33, 0x27, 0x37, 0x22, 0x62, 0xA2, 0xE2, 0x14, 0x0F, 0x86, 0x34};

[[nodiscard]] constexpr bool isForbidden(std::uint8_t opcode) noexcept {
    for (const auto f : kForbiddenOpcodes) {
        if (f == opcode) return true;
    }
    return false;
}

// The only commands that can be turned into a packet. Deliberately absent:
// test mode 0x17, test data 0x35/0x45, syncMode 0x11, exitMode 0x31, the 0x76 motor effects.
enum class Command : std::uint8_t {
    Ping = 0x21,
    FuncReset = 0x36,
    GetBaseInfo = 0x15,
    GetFwInfo = 0x55,
    GetRemoteInfo = 0x18,
    GetKeyEvent = 0x25,
    SetVibrate = 0x16,
    SetTriggerEffect = 0x56,  // typed only: setTriggerEffect(), never buildPacket()
};

inline constexpr std::array<Command, 8> kAllowedCommands{
    Command::Ping,          Command::FuncReset,   Command::GetBaseInfo, Command::GetFwInfo,
    Command::GetRemoteInfo, Command::GetKeyEvent, Command::SetVibrate,  Command::SetTriggerEffect};

// Commands whose bytes are checked field by field, so only their typed encoder builds them.
[[nodiscard]] constexpr bool isTypedOnly(Command command) noexcept {
    return command == Command::SetTriggerEffect;
}

[[nodiscard]] constexpr bool isAllowed(std::uint8_t opcode) noexcept {
    for (const auto c : kAllowedCommands) {
        if (static_cast<std::uint8_t>(c) == opcode) return !isForbidden(opcode);
    }
    return false;
}

namespace detail {
consteval bool allowListIsSafe() {
    for (const auto c : kAllowedCommands) {
        if (isForbidden(static_cast<std::uint8_t>(c))) return false;
    }
    return true;
}
}  // namespace detail
static_assert(detail::allowListIsSafe(), "a forbidden opcode is in the Command allow-list");
static_assert(!isAllowed(0x17) && !isAllowed(0x35) && !isAllowed(0x45),
              "test mode must not be encodable");

// ---- Packets --------------------------------------------------------------

struct Packet {
    std::array<std::uint8_t, kMaxFrameLength> bytes{};
    std::size_t frameLength = 0;       // zero-padded HID frame
    std::size_t meaningfulLength = 0;  // bytes the JS app itself builds (before padding)

    [[nodiscard]] std::span<const std::uint8_t> frame() const noexcept {
        return {bytes.data(), frameLength};
    }
    [[nodiscard]] std::span<const std::uint8_t> meaningful() const noexcept {
        return {bytes.data(), meaningfulLength};
    }
};

// The single place a command becomes bytes: report ID, command byte, payload,
// optional explicit zeros (counted as meaningful), then zero padding.
// Returns nullopt for a non-allow-listed, forbidden or typed-only opcode, or if it does not fit.
[[nodiscard]] std::optional<Packet> buildPacket(
    Command command, std::span<const std::uint8_t> payload = {},
    std::size_t explicitTrailingZeros = 0, std::size_t frameLength = kDefaultFrameLength);

// Motor order: grip L, grip R, trigger L, trigger R; 0..255 unscaled.
[[nodiscard]] std::optional<Packet> setVibrate(
    std::uint8_t gripL, std::uint8_t gripR, std::uint8_t trigL, std::uint8_t trigR,
    Family variant, std::size_t frameLength = kDefaultFrameLength);
[[nodiscard]] std::optional<Packet> ping(std::size_t frameLength = kDefaultFrameLength);
[[nodiscard]] std::optional<Packet> funcReset(std::size_t frameLength = kDefaultFrameLength);
[[nodiscard]] std::optional<Packet> getBaseInfo(std::size_t frameLength = kDefaultFrameLength);
[[nodiscard]] std::optional<Packet> getFwInfo(std::size_t frameLength = kDefaultFrameLength);
[[nodiscard]] std::optional<Packet> getRemoteInfo(std::size_t frameLength = kDefaultFrameLength);
[[nodiscard]] std::optional<Packet> getKeyEvent(std::size_t frameLength = kDefaultFrameLength);

// ---- Live trigger resistance (0x56) -----------------------------------------
// KP70C, confirmed on hardware (docs/protocol/betop-kp70.md T1.4.6): 02 56 side type params...
// The effect expires after a few seconds unless it is re-sent; nothing is stored on the pad.
// Field order and 0-100 ranges are Betop's own presets (kp70c.js config_adapt_mt).
// Follow (4) and Multiple (5) exist on the wire but are deliberately not encodable.
enum class ResistanceSide : std::uint8_t { Left = 0, Right = 1 };
enum class ResistanceType : std::uint8_t {
    None = 0,  // clears the trigger
    Race = 1,  // steady resistance from `start`
    Gun = 2,   // trigger vibration: kicks at a low frequency, a buzz from about 30 (freq ~ Hz)
    Shot = 3,  // a wall at `start` that breaks after `range`
};

struct ResistanceEffect {
    ResistanceType type = ResistanceType::None;
    std::uint8_t start = 0;          // trigger travel 0..100 (all but None)
    std::uint8_t strength = 0;       // 1..100 (all but None)
    std::uint8_t startStrength = 0;  // Gun only, 0..100 ("Vibration Start Force")
    std::uint8_t frequency = 0;      // Gun only, 0..100, roughly Hz
    std::uint8_t range = 0;          // Shot only, 0..100 ("Break Travel")

    friend bool operator==(const ResistanceEffect&, const ResistanceEffect&) = default;
};

inline constexpr std::uint8_t kResistanceMaximum = 100;

// In range for its type, and every field the type does not use is zero.
[[nodiscard]] bool isValidResistance(const ResistanceEffect& effect) noexcept;
// Ten meaningful bytes: 02 56 side type p1..p4 0 0. nullopt unless isValidResistance and the side is 0/1.
[[nodiscard]] std::optional<Packet> setTriggerEffect(
    ResistanceSide side, const ResistanceEffect& effect, std::size_t frameLength = kDefaultFrameLength);

// ---- Replies --------------------------------------------------------------
// Replies start with report ID 0x02 and echo the request command byte. Longer
// (padded) buffers are accepted; shorter than the minimum are rejected.

struct PingReply {  // 0x21, and 0x11 for the syncMode reply
    std::uint8_t currentMode;  // 0 = PC/XInput, 1 = NS
    std::uint8_t defaultMode;
    std::uint8_t currentProfile;
    std::uint8_t appChannel;
    std::uint8_t defaultProfileXInput;
    std::uint8_t defaultProfileNs;
};

struct BaseInfo {  // 0x15
    std::uint8_t batLevel;     // inferred: percent 0..100
    std::uint8_t chargeState;  // low nibble of byte 4; 1 = charging (UI)
    std::uint16_t panelRaw;    // inferred: ADC-coded module/faceplate ID
    std::uint16_t panel;       // floor((raw + 175) / 350) + 1
    std::uint16_t panelMask;   // bit (id-1) = panel active
};

struct FwInfo {  // 0x55
    std::uint8_t fwVer;
    std::uint8_t minorFwVer;
    std::uint8_t locFwVer;
    std::uint8_t fwConn;  // inferred: pad<->dongle link flag
};

struct RemoteInfo {  // 0x18, KP70C dongle mode; inferred: far-end firmware
    std::uint8_t fwVer;
    std::uint8_t minorFwVer;
    std::uint8_t locFwVer;
};

struct KeyBlock {
    // Axes are wire values (the Betop app flips X afterwards); 0x80 is centre.
    std::uint8_t lx, ly, rx, ry, lt, rt;
    // byte6: Up Down Left Right Start Back LS RS; byte7: LB RB FN PROFILE A B X Y;
    // byte8: M1..M6 AI AXIS; byte9: LT RT (KP70C: LTOUCH RTOUCH). LSB first.
    std::array<std::uint8_t, 4> buttons;
};

struct KeyEvent {  // 0x25, 21 bytes
    KeyBlock physical;  // bytes 2..11
    KeyBlock mapped;    // bytes 12..20 (only 9 bytes sent; buttons[3] is always 0)
};

[[nodiscard]] std::optional<PingReply> decodePingReply(std::span<const std::uint8_t> raw) noexcept;
[[nodiscard]] std::optional<BaseInfo> decodeBaseInfo(std::span<const std::uint8_t> raw) noexcept;
[[nodiscard]] std::optional<FwInfo> decodeFwInfo(std::span<const std::uint8_t> raw) noexcept;
[[nodiscard]] std::optional<RemoteInfo> decodeRemoteInfo(std::span<const std::uint8_t> raw) noexcept;
[[nodiscard]] std::optional<KeyEvent> decodeKeyEvent(std::span<const std::uint8_t> raw) noexcept;

}  // namespace asb::betop
