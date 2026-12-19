#ifdef NDEBUG
#undef NDEBUG
#endif

#include "betop/BetopProtocol.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifndef BETOP_GOLDEN_JSON_PATH
#error "BETOP_GOLDEN_JSON_PATH must be defined by CMake"
#endif

namespace {

struct GoldenModel {
    const char* name;
    const char* modelId;
    std::uint16_t padPid;
    std::uint16_t donglePid;
};
struct GoldenEncode {
    const char* name;
    std::vector<std::uint8_t> bytes;
    std::size_t frameLen;
    std::vector<const char*> models;
};
struct GoldenField {
    const char* key;
    long long value;
};
struct GoldenDecode {
    const char* name;
    std::vector<std::uint8_t> raw;
    std::vector<GoldenField> fields;
};

#include "generated/betop_golden.inc"

using namespace asb::betop;

std::uint64_t fnv1a(const std::string& s) {
    std::uint64_t h = 0xCBF29CE484222325ULL;
    for (const unsigned char c : s) {
        h = (h ^ c) * 0x100000001B3ULL;
    }
    return h;
}

long long field(const GoldenDecode& d, const std::string& key) {
    for (const auto& f : d.fields) {
        if (key == f.key) return f.value;
    }
    std::fprintf(stderr, "missing field %s in %s\n", key.c_str(), d.name);
    assert(false);
    return -1;
}

bool inAllowList(unsigned b) {
    for (const auto c : kAllowedCommands) {
        if (static_cast<unsigned>(c) == b) return true;
    }
    return false;
}

void testGoldenFresh() {
    std::ifstream in(BETOP_GOLDEN_JSON_PATH, std::ios::binary);
    assert(in.good());
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    if (fnv1a(text) != kGoldenJsonFnv1a) {
        std::fprintf(stderr,
                     "tests/generated/betop_golden.inc is stale; run "
                     "python scripts/gen_betop_golden_header.py\n");
        assert(false);
    }
    assert(kGoldenVid == kVendorId);
    assert(kGoldenReportId == kReportId);
    assert(kGoldenFrameLen == kDefaultFrameLength);
}

std::optional<Packet> encodeFromVector(const GoldenEncode& e) {
    const auto& b = e.bytes;
    switch (static_cast<Command>(b[1])) {
        case Command::Ping: return ping();
        case Command::FuncReset: return funcReset();
        case Command::GetBaseInfo: return getBaseInfo();
        case Command::GetFwInfo: return getFwInfo();
        case Command::GetRemoteInfo: return getRemoteInfo();
        case Command::GetKeyEvent: return getKeyEvent();
        case Command::SetVibrate:
            return setVibrate(b[2], b[3], b[4], b[5],
                              b.size() == 14 ? Family::Kp70c : Family::Kp70);
        case Command::SetTriggerEffect: {
            ResistanceEffect effect;
            effect.type = static_cast<ResistanceType>(b[3]);
            effect.start = b[4];
            effect.strength = b[5];
            if (effect.type == ResistanceType::Gun) {
                effect.startStrength = b[6];
                effect.frequency = b[7];
            } else if (effect.type == ResistanceType::Shot) {
                effect.range = b[6];
            }
            return setTriggerEffect(static_cast<ResistanceSide>(b[2]), effect);
        }
    }
    return std::nullopt;
}

void testEncode() {
    int encoded = 0;
    int refused = 0;
    for (const auto& e : kGoldenEncode) {
        assert(e.bytes.size() >= 2 && e.bytes[0] == kReportId);
        const auto op = e.bytes[1];
        std::vector<std::uint8_t> frame(e.bytes);
        frame.resize(e.frameLen, 0);
        if (inAllowList(op)) {
            const auto p = encodeFromVector(e);
            assert(p.has_value());
            assert(std::equal(p->meaningful().begin(), p->meaningful().end(), e.bytes.begin(),
                              e.bytes.end()));
            assert(std::equal(p->frame().begin(), p->frame().end(), frame.begin(), frame.end()));
            ++encoded;
        } else {
            // syncMode, exitMode, profile reads, test mode...: not encodable by design.
            assert(!isForbidden(op) || !buildPacket(static_cast<Command>(op)).has_value());
            assert(!buildPacket(static_cast<Command>(op)).has_value());
            ++refused;
        }
    }
    assert(encoded == 22);  // ping, base, key, fw, remote, func_reset + 10 vibrate + 6 trigger effect vectors
    assert(refused > 0);

    // Variant-specific lengths and a custom frame length.
    assert(setVibrate(1, 2, 3, 4, Family::Kp70)->meaningfulLength == 6);
    assert(setVibrate(1, 2, 3, 4, Family::Kp70c)->meaningfulLength == 14);
    assert(setVibrate(1, 2, 3, 4, Family::Kp70c, 65)->frameLength == 65);
    assert(!setVibrate(1, 2, 3, 4, Family::Kp70c, 13).has_value());
    assert(setVibrate(1, 2, 3, 4, Family::Kp70c, 14).has_value());
    assert(!ping(kMaxFrameLength + 1).has_value());
    assert(!ping(3).has_value());
}

void testSafetySweep() {
    for (const auto f : kGoldenForbidden) {
        assert(isForbidden(f));
    }
    assert(kGoldenForbidden.size() == kForbiddenOpcodes.size());
    for (const auto f : kForbiddenOpcodes) {
        assert(std::find(kGoldenForbidden.begin(), kGoldenForbidden.end(), f) !=
               kGoldenForbidden.end());
    }
    const std::array<std::uint8_t, 4> payload{1, 2, 3, 4};
    int encodable = 0;
    for (unsigned b = 0; b < 256; ++b) {
        const auto cmd = static_cast<Command>(b);
        const auto op = static_cast<std::uint8_t>(b);
        const auto p0 = buildPacket(cmd);
        const auto p1 = buildPacket(cmd, payload, 8);
        const bool expected = inAllowList(b) && !isTypedOnly(cmd);  // 0x56 only via setTriggerEffect
        assert(p0.has_value() == expected);
        assert(p1.has_value() == expected);
        assert(isAllowed(op) == inAllowList(b));
        assert(isForbidden(op) == (std::find(kGoldenForbidden.begin(), kGoldenForbidden.end(), op) !=
                                   kGoldenForbidden.end()));
        if (isForbidden(op)) {
            assert(!p0.has_value() && !p1.has_value() && !isAllowed(op));
        }
        if (p0) {
            assert(p0->bytes[0] == kReportId && p0->bytes[1] == op);
            ++encodable;
        }
    }
    assert(encodable == 7);
    assert(isAllowed(0x56) && isTypedOnly(Command::SetTriggerEffect));
    assert(!isAllowed(0x17) && !isAllowed(0x35) && !isAllowed(0x45));
}

ResistanceEffect race(std::uint8_t start, std::uint8_t strength) {
    ResistanceEffect e;
    e.type = ResistanceType::Race;
    e.start = start;
    e.strength = strength;
    return e;
}

void testTriggerEffect() {
    // Bytes: 02 56 side type params..., ten meaningful bytes, zero-padded frame.
    const auto none = setTriggerEffect(ResistanceSide::Left, ResistanceEffect{});
    assert(none && none->meaningfulLength == 10 && none->frameLength == kDefaultFrameLength);
    assert(none->bytes[1] == 0x56 && none->bytes[2] == 0 && none->bytes[3] == 0);

    ResistanceEffect gun;
    gun.type = ResistanceType::Gun;
    gun.start = 10;
    gun.strength = 90;
    gun.startStrength = 5;
    gun.frequency = 87;
    const auto g = setTriggerEffect(ResistanceSide::Right, gun);
    const std::array<std::uint8_t, 10> gunBytes{0x02, 0x56, 1, 2, 10, 90, 5, 87, 0, 0};
    assert(g && std::equal(gunBytes.begin(), gunBytes.end(), g->meaningful().begin()));

    ResistanceEffect shot;
    shot.type = ResistanceType::Shot;
    shot.start = 20;
    shot.strength = 75;
    shot.range = 16;
    const auto sh = setTriggerEffect(ResistanceSide::Right, shot);
    const std::array<std::uint8_t, 10> shotBytes{0x02, 0x56, 1, 3, 20, 75, 16, 0, 0, 0};
    assert(sh && std::equal(shotBytes.begin(), shotBytes.end(), sh->meaningful().begin()));

    // Accepted ranges are Betop's own 0-100 sliders; strength 1-100.
    assert(setTriggerEffect(ResistanceSide::Left, race(0, 1)));
    assert(setTriggerEffect(ResistanceSide::Left, race(100, 100)));
    assert(!setTriggerEffect(ResistanceSide::Left, race(0, 0)));
    assert(!setTriggerEffect(ResistanceSide::Left, race(0, 101)));
    assert(!setTriggerEffect(ResistanceSide::Left, race(101, 50)));
    auto bad = gun;
    bad.frequency = 101;
    assert(!setTriggerEffect(ResistanceSide::Left, bad));
    bad = gun;
    bad.startStrength = 101;
    assert(!setTriggerEffect(ResistanceSide::Left, bad));
    bad = shot;
    bad.range = 101;
    assert(!setTriggerEffect(ResistanceSide::Left, bad));

    // A field the type does not use must be zero, so nothing unexpected reaches the pad.
    auto extra = race(0, 20);
    extra.frequency = 5;
    assert(!setTriggerEffect(ResistanceSide::Left, extra));
    extra = shot;
    extra.startStrength = 1;
    assert(!setTriggerEffect(ResistanceSide::Left, extra));
    ResistanceEffect noneWithData;
    noneWithData.strength = 1;
    assert(!setTriggerEffect(ResistanceSide::Left, noneWithData));

    // Follow (4) and Multiple (5) are not encodable, nor is an unknown side.
    for (const unsigned t : {4U, 5U, 6U, 255U}) {
        auto e = race(0, 20);
        e.type = static_cast<ResistanceType>(t);
        assert(!isValidResistance(e));
        assert(!setTriggerEffect(ResistanceSide::Right, e));
    }
    assert(!setTriggerEffect(static_cast<ResistanceSide>(2), race(0, 20)));
    assert(!setTriggerEffect(ResistanceSide::Right, race(0, 20), 9));  // does not fit
    // The generic path never builds 0x56, whatever the payload.
    const std::array<std::uint8_t, 8> raw{1, 5, 0, 0, 0, 0, 0, 0};
    assert(!buildPacket(Command::SetTriggerEffect, raw).has_value());
}

void testModels() {
    assert(kModels.size() == 16);
    for (const auto& m : kGoldenModels) {
        const auto* pad = findModel(kGoldenVid, m.padPid);
        const auto* dongle = findModel(kGoldenVid, m.donglePid);
        assert(pad && dongle);
        assert(!pad->isDongle && dongle->isDongle);
        assert(std::string(m.modelId).rfind(std::string(pad->modelId), 0) == 0);  // golden id may carry a suffix
        assert(pad->family == (std::string(m.name) == "KP70" ? Family::Kp70 : Family::Kp70c));
        assert(dongle->family == pad->family);
    }
    assert(findModel(0x5173)->modelId == "BTP-KP70C");
    assert(findModel(0x5130)->isDongle);
    assert(findModel(0x5130)->family == Family::Kp70);
    assert(findModel(0x519E)->modelId == "BTP-KP70C4");
    assert(findModel(0x515F)->modelId == "BTP-KP70B");
    assert(findModel(0x516E)->modelId == "BTP-KP70A1");
    assert(findModel(0x518C)->modelId == "BTP-KP70C2");
    assert(findModel(0x519B)->modelId == "BTP-KP70C3");
    assert(findModel(0x518B)->modelId == "BTP-KP70C1");
    assert(findModel(0x1234) == nullptr);
    assert(findModel(0x04B4, 0x5173) == nullptr);
    assert(findModel(0x20DD, 0x5130) == nullptr);  // bootloader VID: never ours
    for (std::size_t i = 0; i < kModels.size(); ++i) {
        for (std::size_t j = i + 1; j < kModels.size(); ++j) assert(kModels[i].pid != kModels[j].pid);
    }
}

void expectKeyBlock(const GoldenDecode& d, const std::string& prefix, const KeyBlock& k) {
    assert(k.lx == field(d, prefix + ".LX_wire"));
    assert(k.ly == field(d, prefix + ".LY"));
    assert(k.rx == field(d, prefix + ".RX_wire"));
    assert(k.ry == field(d, prefix + ".RY"));
    assert(k.lt == field(d, prefix + ".LT"));
    assert(k.rt == field(d, prefix + ".RT"));
}

void testDecode() {
    int decoded = 0;
    for (const auto& d : kGoldenDecode) {
        const std::string name = d.name;
        const std::span<const std::uint8_t> raw(d.raw);
        const bool isPing = name == "ping_reply";
        const bool isBase = name == "base_info_reply";
        const bool isFw = name == "fw_info_reply";
        const bool isRemote = name == "remote_info_reply";
        const bool isKey = name == "key_event_reply";

        // Each decoder accepts exactly its own vector (cross-rejection).
        assert(decodePingReply(raw).has_value() == isPing);
        assert(decodeBaseInfo(raw).has_value() == isBase);
        assert(decodeFwInfo(raw).has_value() == isFw);
        assert(decodeRemoteInfo(raw).has_value() == isRemote);
        assert(decodeKeyEvent(raw).has_value() == isKey);

        if (isPing) {
            const auto r = *decodePingReply(raw);
            assert(r.currentMode == field(d, "current_mode"));
            assert(r.defaultMode == field(d, "default_mode"));
            assert(r.currentProfile == field(d, "current_profile"));
            assert(r.appChannel == field(d, "app_channel"));
            assert(r.defaultProfileXInput == field(d, "default_profile_xinput"));
            assert(r.defaultProfileNs == field(d, "default_profile_ns"));
            std::vector<std::uint8_t> sync(d.raw);
            sync[1] = 0x11;
            assert(decodePingReply(sync).has_value());
        } else if (isBase) {
            const auto r = *decodeBaseInfo(raw);
            assert(r.batLevel == field(d, "bat_level"));
            assert(r.chargeState == field(d, "charge_state"));
            assert(r.panelRaw == field(d, "panel_raw"));
            assert(r.panel == field(d, "panel"));
            assert(r.panelMask == field(d, "panel_mask"));
        } else if (isFw) {
            const auto r = *decodeFwInfo(raw);
            assert(r.fwVer == field(d, "fwver"));
            assert(r.minorFwVer == field(d, "minorfwver"));
            assert(r.locFwVer == field(d, "locfwver"));
            assert(r.fwConn == field(d, "fw_conn"));
        } else if (isRemote) {
            const auto r = *decodeRemoteInfo(raw);
            assert(r.fwVer == field(d, "remote_fwver"));
            assert(r.minorFwVer == field(d, "remote_minorfwver"));
            assert(r.locFwVer == field(d, "remote_locfwver"));
        } else if (isKey) {
            const auto r = *decodeKeyEvent(raw);
            expectKeyBlock(d, "raw", r.physical);
            expectKeyBlock(d, "mapped", r.mapped);
            assert(r.physical.buttons[1] == 0x10);  // A
            assert(r.physical.buttons[3] == 0x02);  // RT digital
            assert(r.mapped.buttons[1] == 0x10);
            assert(r.mapped.buttons[3] == 0);
        } else {
            continue;
        }
        ++decoded;
    }
    assert(decoded == 5);
}

void testMalformed() {
    const auto find = [](const char* n) -> std::vector<std::uint8_t> {
        for (const auto& d : kGoldenDecode) {
            if (std::string(n) == d.name) return d.raw;
        }
        assert(false);
        return {};
    };
    using Decoder = bool (*)(std::span<const std::uint8_t>);
    const struct {
        const char* vec;
        Decoder fn;
    } cases[] = {
        {"ping_reply", [](std::span<const std::uint8_t> r) { return decodePingReply(r).has_value(); }},
        {"base_info_reply", [](std::span<const std::uint8_t> r) { return decodeBaseInfo(r).has_value(); }},
        {"fw_info_reply", [](std::span<const std::uint8_t> r) { return decodeFwInfo(r).has_value(); }},
        {"remote_info_reply", [](std::span<const std::uint8_t> r) { return decodeRemoteInfo(r).has_value(); }},
        {"key_event_reply", [](std::span<const std::uint8_t> r) { return decodeKeyEvent(r).has_value(); }},
    };
    for (const auto& c : cases) {
        auto good = find(c.vec);
        assert(c.fn(good));
        // Padded to a full frame still decodes.
        auto padded = good;
        padded.resize(kDefaultFrameLength, 0);
        assert(c.fn(padded));
        // Every truncation is rejected.
        for (std::size_t n = 0; n < good.size(); ++n) {
            assert(!c.fn(std::span<const std::uint8_t>(good.data(), n)));
        }
        // Wrong report ID, wrong command byte.
        auto badId = good;
        badId[0] = 0x01;
        assert(!c.fn(badId));
        auto badCmd = good;
        badCmd[1] ^= 0xFF;
        assert(!c.fn(badCmd));
    }
    assert(!decodeFwInfo({}));
}

}  // namespace

int main() {
    testGoldenFresh();
    testEncode();
    testSafetySweep();
    testTriggerEffect();
    testModels();
    testDecode();
    testMalformed();
    std::puts("betop_protocol: all tests passed");
    return 0;
}
