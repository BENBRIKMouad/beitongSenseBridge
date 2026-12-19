#!/usr/bin/env python3
"""Safe hidapi probe for BEITONG (Betop) KP70 / KP70 6D controllers (task T1.3).

Run `python tools/betop_probe.py --help`. Every subcommand takes --json, --device,
--pid, --dry-run, --packet-len and --write-mode. --dry-run never opens a device and
needs no `hid` module.

Protocol source: Betop's app JS (kp70c.js and siblings), read as data only.
Wire command byte = op | (sub << 4); every packet starts with report ID 0x02.

IMPORTANT, differs from docs/PLAN.md and the T1.3 brief: the JS builds these bytes
    getBaseInfo   0x5|1<<4 = 0x15    (not 0x51)     getKeyEvent    0x25 (not 0x52)
    getTestData   0x5|3<<4 = 0x35    (not 0x53)     getTestDataExt 0x45 (not 0x54)
    getRemoteInfo 0x8|1<<4 = 0x18    (not 0x81)     getFWInfo      0x55
    saveAppConfig 0x3|1<<4 = 0x13    FLASH WRITE: this is NOT "exit test mode"
    reloadAppConfig 0x23, setRestoreFW 0x33, exitMode 0x1|3<<4 = 0x31
The nibble-swapped bytes from the brief (0x51, 0x52, 0x53, 0x54, 0x81) are unknown
op/sub pairs (0x53 is op 3 = the flash family) and are never sent. The app has no
"exit test mode" command: it just closes. This probe leaves test mode by asking you
to unplug / power-cycle the pad.

SAFETY: Transport.send() is the only path to the device. It calls
assert_packet_allowed() before any write: denied bytes raise ForbiddenCommandError,
anything not on the small allow-list raises too. There is no raw-bytes command.
"""
from __future__ import annotations

import argparse
import atexit
import ctypes
import datetime as _dt
import json
import math
import os
import signal
import sys
import time
from pathlib import Path

# --------------------------------------------------------------------------- tables

VID = 0x20BC
ALT_VID = 0x20DD  # the app registers DONGLE_PID under this VID too (likely update/boot mode); listed, never opened
REPORT_ID = 0x02
DEFAULT_PACKET_LEN = 64  # RegisterDev2(..., 64, ...) in every kp70*.js
APP_WRITE_DELAY_MS = 16  # SetHidWriteDelay(16) in every kp70*.js

# pad PID -> (Betop model id, short slug, description). Dongle PID = pad PID + 1.
MODELS: dict[int, tuple[str, str, str]] = {
    0x512F: ("BTP-KP70A", "KP70", "KP70 AI flagship"),
    0x515F: ("BTP-KP70B", "KP70B", "KP70 AI smart-control flagship"),
    0x516D: ("BTP-KP70A1", "KP70A1", "KP70 Year-of-the-Horse limited"),
    0x5173: ("BTP-KP70C", "KP70C", "KP70 6D upgrade (KP706D)"),
    0x518A: ("BTP-KP70C1", "KP70C1", "KP70 6D collab edition 1"),
    0x518C: ("BTP-KP70C2", "KP70C2", "KP70 6D collab edition 2"),
    0x519B: ("BTP-KP70C3", "KP70C3", "KP70 6D collab edition 3"),
    0x519D: ("BTP-KP70C4", "KP70C4", "KP70 6D collab edition 4"),
}


def cmd_byte(op: int, sub: int) -> int:
    """Wire command byte, exactly as the JS builds it: op | (sub << 4)."""
    if not (0 <= op <= 0xF and 0 <= sub <= 0xF):
        raise ValueError("op and sub are nibbles")
    return op | (sub << 4)


# Hard-coded deny-list. Checked first, in the single send path, before any write.
DENIED_COMMANDS: dict[int, str] = {
    0x13: "saveAppConfig (op 3 sub 1): writes config to flash",
    0x23: "reloadAppConfig (op 3 sub 2): reloads config from flash",
    0x33: "setRestoreFW (op 3 sub 3): restore firmware / factory config",
    0x31: "exitMode (op 1 sub 3): on the T1.3 deny-list",
    0x32: "op 2 sub 3 (unknown profile op): on the T1.3 deny-list",
    0x27: "getMac/setMac (op 7 sub 2): pairing MAC",
    0x37: "getTargetMac/setTargetMac (op 7 sub 3): pairing target MAC",
    0x22: "setProfileData (op 2 sub 2, type 0): profile write",
    0x62: "setProfileData (op 2 sub 2, type 1): profile write",
    0xA2: "setProfileData (op 2 sub 2, type 2): profile write",
    0xE2: "setProfileData (op 2 sub 2, type 3): profile write",
    0x14: "firmware update: asks the pad to reboot into its bootloader",
    0x34: "firmware update: image verification step",
    0x0F: "firmware-data tunnel (T1.2)",
    0x86: "macro recording into the pad (M1-M6)",
}

# Allow-list: cmd -> (name, payload length, fixed payload or None). Bytes after the
# payload must be zero (the vibrate's 8 trailing zero bytes are covered by that).
ALLOWED_COMMANDS: dict[int, tuple[str, int, bytes | None]] = {
    0x15: ("getBaseInfo", 0, b""),
    0x25: ("getKeyEvent", 0, b""),
    0x55: ("getFWInfo", 0, b""),
    0x18: ("getRemoteInfo", 0, b""),
    0x16: ("setVibrate", 4, None),
    0x36: ("setFuncReset", 0, b""),
    0x17: ("enterTestMode", 1, b"\x01"),
    0x35: ("getTestData", 0, b""),
    0x45: ("getTestDataExt", 0, b""),
    0x21: ("ping (syncMode type 2)", 2, b"\x00\x10"),
    # Live trigger effect (T1.4.5/T1.4.6): side, type, up to 4 params, 2 damp bytes. Checked
    # byte by byte against TRIGGER_EFFECTS in _check_trigger_effect().
    0x56: ("setTriggerEffect", 8, None),
    # Motor effects (btGameCenterDet 2026-12-19), sub-command in the first payload byte. Payload =
    # the 35-byte packet of sender 0x1401de000 minus the header. Only two forms pass _check_motor_effect():
    # sub 01 shoulder "Vibration" (sub, side, step count, 10 x (strength, time), rest zero) and
    # subs 02/04 trigger presets, byte for byte as Betop builds them (TRIGGER_PRESETS).
    0x76: ("setMotorEffect", 33, None),
}

CMD_TRIGGER_EFFECT = 0x56
TRIGGER_SIDES = {"left": 0, "right": 1}  # side 1 = right confirmed on hardware (T1.4.6)
# type name -> (wire type, [(parameter, min, max), ...] in wire order). The order matches Betop's own
# KP70C presets (kp70c.js config_adapt_mt: race start/streng, gun start/streng/start_streng/freq, shot
# start/streng/range) and hardware; the ranges are the app's 1-100 sliders (Trigger Lock uses 100).
TRIGGER_EFFECTS: dict[str, tuple[int, list[tuple[str, int, int]]]] = {
    "none": (0, []),
    "race": (1, [("start", 0, 100), ("strength", 1, 100)]),
    "gun": (2, [("start", 0, 100), ("strength", 1, 100), ("start_strength", 0, 100), ("freq", 0, 100)]),
    "shot": (3, [("start", 0, 100), ("strength", 1, 100), ("range", 0, 100)]),
    # Follow's last byte is the helper's `followVibration` flag (stored with setne, so 0/1; parser
    # 0x1402cce4b-0x1402cce72, builder 0x1401dd011). The byte before it (e+0x30) stays 0.
    # Its strength goes to 100: Betop sends 100 itself next to its trigger presets (0x1402a7626).
    "follow": (4, [("start", 0, 100), ("strength", 1, 100), ("threshold", 0, 2), ("freq", 1, 99),
                   ("_damp", 0, 0), ("follow_vibration", 0, 1)]),
}
# Parameters starting with "_" are fixed at their default and get no CLI option.
CMD_SHOULDER = 0x76
SHOULDER_SUB_VIBRATION = 0x01
SHOULDER_SIDES = {"left": 0, "right": 1}  # inferred: 0 = left, like 0x56
SHOULDER_STEPS_MAX = 10
# Betop's configs use strengths up to 255 and times of 10-20; the probe caps both lower.
SHOULDER_STRENGTH_MAX = 200
SHOULDER_TIME_MAX = 50
SHOULDER_FORM_LEN = 23  # sub, side, step count, 10 x (strength, time)

# Trigger presets: 02 76 mode side + 31 bytes = a step count, then count x 3-byte steps, the rest zero.
# Copied from btGameCenterDet's preset builder 0x1401de880 (the GBK names it compares against); the
# meaning of the three step bytes is unknown (the middle one looks like a strength, 30..230). Betop
# sends only mode 2 (mostly 无 on both sides, as a reset) and mode 4 (the active presets), so only
# those two modes pass. Name -> (Betop's name, steps).
TRIGGER_PRESETS: dict[str, tuple[str, list[tuple[int, int, int]]]] = {
    "none": ("无", [(0, 100, 1)]),
    "heavy-truck": ("重卡车", [(22, 200, 10)]),
    "formula-kart": ("方程式卡丁车", [(13, 200, 10)]),
    "sports-car": ("跑车", [(20, 200, 10)]),
    "bow": ("弓箭", [(7, 200, 10)]),
    "greatsword": ("重剑", [(9, 50, 2), (5, 130, 5), (16, 150, 20), (18, 100, 10)]),
    "fist": ("拳", [(15, 200, 3)]),
    "club": ("棍棒", [(14, 130, 5), (5, 110, 3), (9, 150, 3)]),
    "machine-gun": ("机枪", [(9, 100, 3), (0, 100, 1)] * 4),
    "charge-gun": ("蓄能枪", [(22, 30, 2), (22, 50, 3), (22, 80, 5), (22, 120, 8), (22, 170, 10), (22, 230, 20)]),
    "pistol": ("手枪", [(9, 150, 3)]),
    "sniper": ("狙击", [(10, 150, 5), (0, 100, 10), (9, 200, 2), (18, 150, 10)]),
}
TRIGGER_PRESET_MODES = (2, 4)
TRIGGER_PRESET_BODY_LEN = 31

TRIGGER_DEFAULTS = {"start": 0, "strength": 20, "start_strength": 20, "freq": 20, "range": 20, "threshold": 0,
                    "follow_vibration": 0, "_damp": 0}

CMD_BASE_INFO, CMD_KEY_EVENT, CMD_FW_INFO, CMD_REMOTE_INFO = 0x15, 0x25, 0x55, 0x18
CMD_VIBRATE, CMD_RESET, CMD_TEST_MODE, CMD_TEST_DATA, CMD_TEST_DATA_EXT, CMD_PING = (
    0x16, 0x36, 0x17, 0x35, 0x45, 0x21)

MOTORS = ("gripL", "gripR", "trigL", "trigR")


class ForbiddenCommandError(RuntimeError):
    """Raised before any write when a packet is denied or not on the allow-list."""


def assert_packet_allowed(packet: bytes) -> None:
    packet = bytes(packet)
    if len(packet) < 2:
        raise ForbiddenCommandError("packet shorter than report ID + command byte")
    if packet[0] != REPORT_ID:
        raise ForbiddenCommandError(f"report ID 0x{packet[0]:02X} refused (only 0x02)")
    cmd = packet[1]
    if cmd in DENIED_COMMANDS:
        raise ForbiddenCommandError(f"command 0x{cmd:02X} is deny-listed: {DENIED_COMMANDS[cmd]}")
    spec = ALLOWED_COMMANDS.get(cmd)
    if spec is None:
        raise ForbiddenCommandError(f"command 0x{cmd:02X} is not on the allow-list")
    name, plen, fixed = spec
    payload = packet[2:2 + plen]
    if len(payload) != plen:
        raise ForbiddenCommandError(f"{name}: payload must be {plen} bytes")
    if fixed is not None and payload != fixed:
        raise ForbiddenCommandError(f"{name}: payload must be {fixed.hex(' ')}")
    if any(packet[2 + plen:]):
        raise ForbiddenCommandError(f"{name}: bytes after the payload must be zero")
    if cmd == CMD_TRIGGER_EFFECT:
        _check_trigger_effect(packet)
    if cmd == CMD_SHOULDER:
        _check_motor_effect(packet)


def _check_motor_effect(packet: bytes) -> None:
    sub = packet[2]
    if sub == SHOULDER_SUB_VIBRATION:
        _check_shoulder(packet)
    elif sub in TRIGGER_PRESET_MODES:
        _check_trigger_preset(packet)
    else:
        raise ForbiddenCommandError(f"setMotorEffect: sub-command {sub} is not allowed "
                                    f"(only 01 shoulder, {'/'.join(f'{m:02}' for m in TRIGGER_PRESET_MODES)} presets)")


def preset_body(name: str) -> bytes:
    steps = TRIGGER_PRESETS[name][1]
    body = [len(steps)] + [b for step in steps for b in step]
    return bytes(body + [0] * (TRIGGER_PRESET_BODY_LEN - len(body)))


def preset_payload(mode: int, side: int, name: str) -> bytes:
    return bytes([mode, side]) + preset_body(name)


def _check_trigger_preset(packet: bytes) -> None:
    """02 76 mode side + one of Betop's preset bodies, unchanged."""
    side, body = packet[3], packet[4:4 + TRIGGER_PRESET_BODY_LEN]
    if side not in (0, 1):
        raise ForbiddenCommandError(f"setMotorEffect: preset side must be 0 or 1, not {side}")
    if not any(body == preset_body(name) for name in TRIGGER_PRESETS):
        raise ForbiddenCommandError("setMotorEffect: preset body must be one of Betop's presets, byte for byte")


def _check_shoulder(packet: bytes) -> None:
    """02 76 01 side step s1 t1 ... s10 t10: only the shoulder Vibration form."""
    sub, side, step = packet[2], packet[3], packet[4]
    pairs = packet[5:25]
    if sub != SHOULDER_SUB_VIBRATION:
        raise ForbiddenCommandError(f"setShoulderVibration: only sub-command 01, not {sub}")
    if any(packet[2 + SHOULDER_FORM_LEN:]):
        raise ForbiddenCommandError("setShoulderVibration: bytes after the 23-byte form must be zero")
    if side not in (0, 1):
        raise ForbiddenCommandError(f"setShoulderVibration: side must be 0 or 1, not {side}")
    if not 1 <= step <= SHOULDER_STEPS_MAX:
        raise ForbiddenCommandError(f"setShoulderVibration: step count must be 1..{SHOULDER_STEPS_MAX}")
    for i in range(SHOULDER_STEPS_MAX):
        strength, duration = pairs[2 * i], pairs[2 * i + 1]
        if i >= step:
            if strength or duration:
                raise ForbiddenCommandError(f"setShoulderVibration: step {i + 1} is past the count and must be 0")
        elif strength > SHOULDER_STRENGTH_MAX or not 1 <= duration <= SHOULDER_TIME_MAX:
            raise ForbiddenCommandError(f"setShoulderVibration: step {i + 1} needs strength "
                                        f"0..{SHOULDER_STRENGTH_MAX} and time 1..{SHOULDER_TIME_MAX}")


def shoulder_payload(side: int, steps: list[tuple[int, int]]) -> bytes:
    body = [SHOULDER_SUB_VIBRATION, side, len(steps)]
    for strength, duration in steps:
        body += [strength, duration]
    return bytes(body + [0] * (SHOULDER_FORM_LEN - len(body)))


def parse_shoulder_steps(text: str) -> list[tuple[int, int]]:
    """'160:20' or '200:10,100:10' -> [(strength, time), ...]."""
    steps = []
    for part in text.split(","):
        strength, _, duration = part.strip().partition(":")
        steps.append((int(strength, 0), int(duration, 0)))
    if not 1 <= len(steps) <= SHOULDER_STEPS_MAX:
        raise ValueError(f"1..{SHOULDER_STEPS_MAX} steps")
    return steps


def _check_trigger_effect(packet: bytes) -> None:
    """02 56 side type params... damp1 damp2: every byte checked against TRIGGER_EFFECTS."""
    side, kind = packet[2], packet[3]
    if side not in (0, 1):
        raise ForbiddenCommandError(f"setTriggerEffect: side must be 0 or 1, not {side}")
    spec = next(((name, params) for name, (wire, params) in TRIGGER_EFFECTS.items() if wire == kind), None)
    if spec is None:
        raise ForbiddenCommandError(f"setTriggerEffect: type {kind} is not allowed "
                                    f"(only {', '.join(TRIGGER_EFFECTS)})")
    name, params = spec
    for i, (param, lo, hi) in enumerate(params):
        v = packet[4 + i]
        if not lo <= v <= hi:
            raise ForbiddenCommandError(f"setTriggerEffect: {name} {param} must be {lo}..{hi}, not {v}")
    rest = packet[4 + len(params):10]  # the two trailing bytes and unused parameter slots
    if any(rest):
        raise ForbiddenCommandError(f"setTriggerEffect: {name}: trailing bytes (meaning unknown) and "
                                    "unused slots must be 0")


def trigger_effect_payload(side: int, kind: str, **values: int) -> bytes:
    wire, params = TRIGGER_EFFECTS[kind]
    unknown = set(values) - {p for p, _, _ in params}
    if unknown:
        raise ValueError(f"{kind} takes no {', '.join(sorted(unknown))}")
    body = [side, wire] + [values.get(p, TRIGGER_DEFAULTS[p]) for p, _, _ in params]
    return bytes(body + [0] * (8 - len(body)))


def build_packet(cmd: int, payload: bytes = b"", length: int = DEFAULT_PACKET_LEN) -> bytes:
    """Report ID + command + payload, zero-padded to `length` (which includes the ID)."""
    body = bytes([REPORT_ID, cmd]) + bytes(payload)
    if len(body) > length:
        raise ValueError(f"packet needs {len(body)} bytes, packet length is {length}")
    packet = body + bytes(length - len(body))
    assert_packet_allowed(packet)
    return packet


def vibrate_payload(grip_l: int, grip_r: int, trig_l: int, trig_r: int) -> bytes:
    levels = (grip_l, grip_r, trig_l, trig_r)
    if any(not (0 <= v <= 255) for v in levels):
        raise ValueError("vibrate levels are 0..255")
    return bytes(levels)  # + 8 zero bytes in the JS, provided by the zero padding


def motor_levels(motor: str, level: int) -> tuple[int, int, int, int]:
    if motor == "all":
        return (level,) * 4  # type: ignore[return-value]
    return tuple(level if m == motor else 0 for m in MOTORS)  # type: ignore[return-value]


# --------------------------------------------------------------------------- pure helpers

def model_for_pid(pid: int) -> dict | None:
    """{'model', 'slug', 'name', 'connection', 'pad_pid'} or None for unknown PIDs."""
    if pid in MODELS:
        mid, slug, name = MODELS[pid]
        return {"model": mid, "slug": slug, "name": name, "connection": "wired", "pad_pid": pid}
    if pid - 1 in MODELS:
        mid, slug, name = MODELS[pid - 1]
        return {"model": mid, "slug": slug, "name": name, "connection": "dongle", "pad_pid": pid - 1}
    return None


def hexs(data) -> str:
    return bytes(data).hex(" ").upper()


def trim_packet(packet: bytes) -> bytes:
    """Drop the zero padding but keep report ID, command and the full defined payload."""
    packet = bytes(packet)
    keep = 2 + ALLOWED_COMMANDS.get(packet[1], ("", 0, None))[1] if len(packet) > 1 else len(packet)
    return packet[:max(keep, len(packet.rstrip(b"\x00")))]


def _u16(d: bytes, i: int) -> int:
    return d[i] | (d[i + 1] << 8)  # PROT_BE = 0: little-endian


def _i16(d: bytes, i: int) -> int:
    v = _u16(d, i)
    return v - 0x10000 if v & 0x8000 else v


def decode_reply(data) -> dict | None:
    """Decode a vendor reply (byte 0 = report ID 0x02) using the JS _datacb layout."""
    d = bytes(data)
    if len(d) < 2 or d[0] != REPORT_ID:
        return None
    h = d[1]
    op, sub = h & 0xF, h >> 4
    out: dict = {"op": op, "sub": sub}

    def need(n: int) -> bool:
        return len(d) >= n

    if op == 0x1 and sub in (1, 2) and need(5):
        out.update(kind="sync" if sub == 1 else "ping", mode_cur=d[2] & 0xF, mode_default=d[2] >> 4,
                   profile_cur=d[3] & 0xF, app_channel=d[3] >> 4,
                   default_profile_xinput=d[4] & 0xF, default_profile_ns=d[4] >> 4)
    elif op == 0x5 and sub == 1 and need(11):
        out.update(kind="base_info", battery_level=d[2], charge_state=d[4] & 0xF,
                   panel=_u16(d, 7), panel_mask=_u16(d, 9))
    elif op == 0x5 and sub == 5 and need(6):
        out.update(kind="fw_info", fw=f"{d[2]}.{d[3]}.{d[4]}", fw_conn=d[5])
    elif op == 0x8 and sub == 1 and need(5):
        out.update(kind="remote_fw_info", fw=f"{d[2]}.{d[3]}.{d[4]}")
    elif op == 0x5 and sub == 2 and need(21):
        out.update(kind="key_event", raw10=hexs(d[2:12]), key9=hexs(d[12:21]))
    elif op == 0x5 and sub in (3, 4) and need(15):
        out.update(kind="test_data" if sub == 3 else "test_data_ext",
                   gyr=[_i16(d, 2), _i16(d, 4), _i16(d, 6)],
                   acc=[_i16(d, 8), _i16(d, 10), _i16(d, 12)], mode_sw=d[14])
        if sub == 3 and need(20):
            out.update(cali_result=_u16(d, 15), stick_level_l=d[17], stick_level_r=d[18],
                       stick_touch_l=d[19] & 1, stick_touch_r=(d[19] >> 1) & 1)
        if sub == 4 and need(51):
            names = ["lx_adc", "ly_adc", "rx_adc", "ry_adc", "lt_adc", "rt_adc",
                     "lx_max", "ly_max", "rx_max", "ry_max", "lx_min", "ly_min", "rx_min", "ry_min",
                     "lt_max", "rt_max", "lt_min", "rt_min"]
            out.update({n: _u16(d, 15 + 2 * i) for i, n in enumerate(names)})
    elif op == 0x7 and sub == 1:
        out.update(kind="test_mode_ack")
    else:
        out.update(kind="unknown")
    return out


# HID report descriptor: we only need report sizes per (kind, report ID).
def parse_report_descriptor(desc) -> dict:
    """Return {'input'|'output'|'feature': {report_id: bytes_including_id_if_nonzero}}."""
    d = bytes(desc)
    bits: dict[str, dict[int, int]] = {"input": {}, "output": {}, "feature": {}}
    state = {"size": 0, "count": 0, "id": 0}
    stack: list[dict] = []
    i = 0
    while i < len(d):
        prefix = d[i]
        if prefix == 0xFE:  # long item
            if i + 1 >= len(d):
                break
            i += 3 + d[i + 1]
            continue
        size = (0, 1, 2, 4)[prefix & 3]
        typ, tag = (prefix >> 2) & 3, prefix >> 4
        val = int.from_bytes(d[i + 1:i + 1 + size], "little") if size else 0
        i += 1 + size
        if typ == 1:  # global
            if tag == 0x7:
                state["size"] = val
            elif tag == 0x8:
                state["id"] = val
            elif tag == 0x9:
                state["count"] = val
            elif tag == 0xA:
                stack.append(dict(state))
            elif tag == 0xB and stack:
                state = stack.pop()
        elif typ == 0 and tag in (0x8, 0x9, 0xB):  # Input / Output / Feature
            kind = {0x8: "input", 0x9: "output", 0xB: "feature"}[tag]
            rid = state["id"]
            bits[kind][rid] = bits[kind].get(rid, 0) + state["size"] * state["count"]
    out: dict[str, dict[int, int]] = {}
    for kind, per_id in bits.items():
        out[kind] = {rid: (b + 7) // 8 + (1 if rid else 0) for rid, b in per_id.items() if b}
    return out


def packet_len_from_descriptor(desc_info: dict | None, write_mode: str) -> int | None:
    if not desc_info:
        return None
    return desc_info.get("feature" if write_mode == "feature" else "output", {}).get(REPORT_ID)


def percentile(values: list[float], p: float) -> float | None:
    if not values:
        return None
    s = sorted(values)
    k = max(0, min(len(s) - 1, math.ceil(p / 100.0 * len(s)) - 1))  # nearest rank
    return s[k]


def capture_filename(slug: str, connection: str, when: _dt.datetime) -> str:
    return f"{slug}-{connection}-{when.strftime('%Y%m%d-%H%M%S')}.txt"


VENDOR_USAGE_PAGE = 0x00FF
VENDOR_USAGE = 0x0003


def select_interface(infos: list[dict], device: str | None, pid: int | None) -> dict:
    """Pick the interface to open. `device` is a `list` index or a HID path."""
    if device is not None:
        if device.isdigit():
            idx = int(device)
            for info in infos:
                if info["index"] == idx:
                    return info
            raise LookupError(f"no interface with index {idx}; run `list`")
        for info in infos:
            if info["path"] == device:
                return info
        raise LookupError(f"no interface with path {device!r}; run `list`")
    cands = [i for i in infos if i["vid"] == VID and i["model"] is not None]
    if pid is not None:
        cands = [i for i in cands if i["pid"] == pid]
    # Same match as the engine (BetopController.h kVendorUsagePage/kVendorUsage). Never fall back
    # to the gamepad collection: it has no output report 0x02, so every write fails there.
    vendor = [i for i in cands
              if i["usage_page"] == VENDOR_USAGE_PAGE and i["usage"] == VENDOR_USAGE]
    if not vendor:
        raise LookupError("no KP70 vendor interface (usage page 0x00FF, usage 0x0003) found; "
                          "run `list` and pass --device")
    return vendor[0]


# --------------------------------------------------------------------------- environment

def import_hid():
    try:
        import hid  # noqa: PLC0415 (lazy on purpose: --dry-run and tests work without it)
    except ImportError as e:
        raise SystemExit("The `hid` module is missing. Install it with `pip install hidapi` "
                         "(see tools/requirements.txt), or use --dry-run.") from e
    return hid


def xinput_slots() -> list[dict] | None:
    """XInputGetState on slots 0..3. None if XInput is unavailable (non-Windows)."""
    if os.name != "nt":
        return None

    class GAMEPAD(ctypes.Structure):
        _fields_ = [("wButtons", ctypes.c_ushort), ("bLeftTrigger", ctypes.c_ubyte),
                    ("bRightTrigger", ctypes.c_ubyte), ("sThumbLX", ctypes.c_short),
                    ("sThumbLY", ctypes.c_short), ("sThumbRX", ctypes.c_short),
                    ("sThumbRY", ctypes.c_short)]

    class STATE(ctypes.Structure):
        _fields_ = [("dwPacketNumber", ctypes.c_uint), ("Gamepad", GAMEPAD)]

    dll = None
    for name in ("xinput1_4", "xinput1_3", "xinput9_1_0"):
        try:
            dll = ctypes.WinDLL(name)
            break
        except OSError:
            continue
    if dll is None:
        return None
    slots = []
    for i in range(4):
        st = STATE()
        rc = dll.XInputGetState(i, ctypes.byref(st))
        g = st.Gamepad
        slots.append({"slot": i, "connected": rc == 0, "rc": rc,
                      "buttons": f"0x{g.wButtons:04X}" if rc == 0 else None,
                      "lt": g.bLeftTrigger if rc == 0 else None,
                      "rt": g.bRightTrigger if rc == 0 else None})
    return slots


def _s(v) -> str:
    if v is None:
        return ""
    return v.decode(errors="replace") if isinstance(v, bytes) else str(v)


def enumerate_interfaces(hid, with_descriptor: bool = True) -> list[dict]:
    raw = [d for vid in (VID, ALT_VID) for d in hid.enumerate(vid, 0)]
    raw.sort(key=lambda d: (d["vendor_id"], d["product_id"], d.get("interface_number", -1),
                            d.get("usage_page", 0), d.get("usage", 0), _s(d["path"])))
    infos = []
    for idx, d in enumerate(raw):
        m = model_for_pid(d["product_id"]) if d["vendor_id"] == VID else None
        info = {
            "index": idx, "path": _s(d["path"]), "_raw_path": d["path"],
            "vid": d["vendor_id"], "pid": d["product_id"],
            "model": m["model"] if m else None, "slug": m["slug"] if m else None,
            "model_name": m["name"] if m else None,
            "connection": m["connection"] if m else ("alt-vid (update mode?)" if d["vendor_id"] == ALT_VID else "unknown"),
            "interface_number": d.get("interface_number"),
            "usage_page": d.get("usage_page", 0), "usage": d.get("usage", 0),
            "product": _s(d.get("product_string")), "manufacturer": _s(d.get("manufacturer_string")),
            "serial": _s(d.get("serial_number")), "release": d.get("release_number"),
        }
        if with_descriptor and d["vendor_id"] == VID:  # read-only open, no writes
            try:
                dev = hid.device()
                dev.open_path(d["path"])
                try:
                    desc = bytes(dev.get_report_descriptor())
                finally:
                    dev.close()
                info["descriptor_hex"] = hexs(desc)
                info["reports"] = parse_report_descriptor(desc)
            except Exception as e:  # noqa: BLE001 (record, never fail the listing)
                info["descriptor_error"] = repr(e)
        infos.append(info)
    return infos


# --------------------------------------------------------------------------- output

class Log:
    def __init__(self, json_mode: bool, stream=None):
        self.stream = stream or (sys.stderr if json_mode else sys.stdout)
        self.lines: list[str] = []

    def __call__(self, msg: str = "") -> None:
        self.lines.append(msg)
        print(msg, file=self.stream, flush=True)


# --------------------------------------------------------------------------- transports

class Transport:
    """The only object that writes to a device. send() is the single write path."""

    dry_run = False

    def __init__(self, packet_len: int, write_mode: str, log: Log, read_len: int = 64):
        self.packet_len = packet_len
        self.write_mode = write_mode
        self.read_len = read_len
        self.log = log
        self.record_tx = True
        self.tx: list[dict] = []
        self._t0 = time.perf_counter()

    def now(self) -> float:
        return time.perf_counter() - self._t0

    def sleep(self, seconds: float) -> None:
        if seconds > 0:
            time.sleep(seconds)

    def send(self, packet: bytes) -> float:
        """Check, then write. Returns write latency in seconds."""
        packet = bytes(packet)
        assert_packet_allowed(packet)  # raises before any byte leaves the process
        t = self.now()
        self._io_write(packet)
        dt = self.now() - t
        if self.record_tx:
            self.tx.append({"t": round(t, 4), "hex": hexs(trim_packet(packet)),
                            "name": ALLOWED_COMMANDS[packet[1]][0]})
        return dt

    def _io_write(self, packet: bytes) -> None:
        raise NotImplementedError

    def read(self, timeout_ms: int) -> bytes | None:
        raise NotImplementedError

    def close(self) -> None:
        pass


class HidTransport(Transport):
    def __init__(self, dev, packet_len: int, write_mode: str, log: Log, read_len: int = 64):
        super().__init__(packet_len, write_mode, log, read_len)
        self.dev = dev

    def _io_write(self, packet: bytes) -> None:
        assert_packet_allowed(packet)  # defence in depth: checked again next to the I/O call
        if self.write_mode == "feature":
            n = self.dev.send_feature_report(packet)
        else:
            n = self.dev.write(packet)
        if n is not None and n < 0:
            raise OSError(f"hid write returned {n}")

    def read(self, timeout_ms: int) -> bytes | None:
        data = self.dev.read(self.read_len, timeout_ms)
        return bytes(data) if data else None

    def close(self) -> None:
        try:
            self.dev.close()
        except Exception:  # noqa: BLE001
            pass


class DryRunTransport(Transport):
    """Prints packets instead of writing them. Virtual clock so loops end instantly."""

    dry_run = True

    def __init__(self, packet_len: int, write_mode: str, log: Log, read_len: int = 64):
        super().__init__(packet_len, write_mode, log, read_len)
        self._vt = 0.0

    def now(self) -> float:
        return self._vt

    def sleep(self, seconds: float) -> None:
        self._vt += max(0.0, seconds)

    def _io_write(self, packet: bytes) -> None:
        assert_packet_allowed(packet)
        self._vt += 0.001
        head = trim_packet(packet)
        self.log(f"  TX[dry-run] {hexs(head):<18} + {len(packet) - len(head)} zero bytes = {len(packet)}"
                 f"  ({ALLOWED_COMMANDS[packet[1]][0]})")

    def read(self, timeout_ms: int) -> bytes | None:
        self._vt += timeout_ms / 1000.0
        return None


def send_command(t: Transport, cmd: int, payload: bytes = b"") -> float:
    return t.send(build_packet(cmd, payload, t.packet_len))


def send_vibrate(t: Transport, levels: tuple[int, int, int, int]) -> float:
    return send_command(t, CMD_VIBRATE, vibrate_payload(*levels))


class FeedbackGuard:
    """Zero vibrate (twice, like the app's vib_change=2) + 0x36 reset on exit, Ctrl+C and atexit."""

    def __init__(self, t: Transport):
        self.t = t
        self.armed = False

    def __enter__(self):
        self.armed = True
        atexit.register(self.stop)
        return self

    def __exit__(self, *exc):
        self.stop()
        atexit.unregister(self.stop)
        return False

    def stop(self) -> None:
        if not self.armed:
            return
        self.armed = False
        was = self.t.record_tx
        self.t.record_tx = True
        for cmd, payload in ((CMD_VIBRATE, bytes(4)), (CMD_VIBRATE, bytes(4)), (CMD_RESET, b"")):
            try:
                send_command(self.t, cmd, payload)
            except Exception as e:  # noqa: BLE001 (keep trying the remaining stop packets)
                self.t.log(f"  ! stop packet 0x{cmd:02X} failed: {e!r}")
        self.t.record_tx = was
        self.t.log("  stop sent: vibrate 0 0 0 0 (x2) + reset 0x36")


class TriggerEffectGuard:
    """Clears both triggers (type None) on exit, Ctrl+C and atexit."""

    def __init__(self, t: Transport):
        self.t = t
        self.armed = False

    def __enter__(self):
        self.armed = True
        atexit.register(self.stop)
        return self

    def __exit__(self, *exc):
        self.stop()
        atexit.unregister(self.stop)
        return False

    def stop(self) -> None:
        if not self.armed:
            return
        self.armed = False
        for side in (0, 1):
            try:
                send_command(self.t, CMD_TRIGGER_EFFECT, trigger_effect_payload(side, "none"))
            except Exception as e:  # noqa: BLE001 (still try the other side)
                self.t.log(f"  ! clear trigger {side} failed: {e!r}")
            self.t.sleep(APP_WRITE_DELAY_MS / 1000.0)
        self.t.log("  stop sent: trigger effect None on side 0 and side 1")


# --------------------------------------------------------------------------- device opening

def open_transport(args, log: Log) -> tuple[Transport, dict]:
    if args.dry_run:
        pid = args.pid if args.pid is not None else 0x5173
        m = model_for_pid(pid) or {"slug": f"unknown-{pid:04X}", "connection": "unknown", "model": None}
        plen = args.packet_len or DEFAULT_PACKET_LEN
        log(f"[dry-run] no device opened; PID 0x{pid:04X} ({m['slug']}, {m['connection']}), "
            f"packet length {plen}, write mode {args.write_mode}")
        info = {"index": None, "path": None, "vid": VID, "pid": pid, "slug": m["slug"],
                "connection": m["connection"], "model": m.get("model"), "packet_len": plen}
        return DryRunTransport(plen, args.write_mode, log), info

    hid = import_hid()
    infos = enumerate_interfaces(hid, with_descriptor=False)
    info = select_interface(infos, args.device, args.pid)
    if info["vid"] != VID:
        raise SystemExit("refusing to open a non-0x20BC interface (alt VID is likely update mode)")
    dev = hid.device()
    dev.open_path(info["_raw_path"])
    desc_info = None
    try:
        desc = bytes(dev.get_report_descriptor())
        desc_info = parse_report_descriptor(desc)
        info["descriptor_hex"] = hexs(desc)
        info["reports"] = desc_info
    except Exception as e:  # noqa: BLE001
        info["descriptor_error"] = repr(e)
    from_desc = packet_len_from_descriptor(desc_info, args.write_mode)
    plen = args.packet_len or from_desc or DEFAULT_PACKET_LEN
    read_len = max([64] + list((desc_info or {}).get("input", {}).values()))
    info["packet_len"] = plen
    info["packet_len_source"] = ("--packet-len" if args.packet_len else
                                 "report descriptor" if from_desc else "fallback 64")
    log(f"opened #{info['index']} {info['slug'] or 'unknown'} ({info['connection']}) "
        f"PID 0x{info['pid']:04X} if={info['interface_number']} "
        f"usage {info['usage_page']:04X}:{info['usage']:04X} "
        f"packet length {plen} ({info['packet_len_source']}), write mode {args.write_mode}")
    if desc_info is not None and from_desc is None:
        log(f"  ! descriptor has no {args.write_mode} report with ID 0x02 on this interface "
            f"(reports: {desc_info}); the write may fail, try another --device or --write-mode")
    info.pop("_raw_path", None)
    return HidTransport(dev, plen, args.write_mode, log, read_len), info


def reply_entry(t: Transport, data: bytes, t_rx: float) -> dict:
    return {"t": round(t_rx, 4), "len": len(data), "hex": hexs(data), "decoded": decode_reply(data)}


def collect(t: Transport, seconds: float, log: Log, label: str = "RX") -> list[dict]:
    out = []
    end = t.now() + seconds
    while t.now() < end:
        data = t.read(max(1, min(10, int((end - t.now()) * 1000))))
        if data:
            e = reply_entry(t, data, t.now())
            out.append(e)
            log(f"  {label} t={e['t']:9.4f} len={e['len']:3d} {e['hex']}  {fmt_decoded(e['decoded'])}")
    return out


def fmt_decoded(d: dict | None) -> str:
    if not d:
        return ""
    return "{" + ", ".join(f"{k}={v}" for k, v in d.items() if k not in ("op", "sub")) + "}"


# --------------------------------------------------------------------------- subcommands

def cmd_list(args, log: Log) -> dict:
    if args.dry_run:
        log("[dry-run] would enumerate VID 0x20BC (+0x20DD) HID interfaces and call XInputGetState 0..3")
        table = [{"pad_pid": f"0x{p:04X}", "dongle_pid": f"0x{p + 1:04X}", "model": v[0], "slug": v[1],
                  "name": v[2]} for p, v in MODELS.items()]
        for r in table:
            log(f"  {r['pad_pid']} / {r['dongle_pid']}  {r['model']:<11} {r['name']}")
        return {"dry_run": True, "known_models": table}
    hid = import_hid()
    infos = enumerate_interfaces(hid, with_descriptor=not getattr(args, "no_descriptor", False))
    for i in infos:
        i.pop("_raw_path", None)
    xin = xinput_slots()
    log(f"{len(infos)} HID interface(s) for VID 0x20BC/0x20DD:")
    for i in infos:
        log(f"  #{i['index']} VID {i['vid']:04X} PID {i['pid']:04X} {i['slug'] or '?':<7} {i['connection']:<7} "
            f"if={i['interface_number']} usage {i['usage_page']:04X}:{i['usage']:04X} "
            f"product={i['product']!r}")
        log(f"      path={i['path']}")
        if "reports" in i:
            log(f"      report sizes (bytes incl. ID): {json.dumps(i['reports'])}")
        if "descriptor_error" in i:
            log(f"      descriptor: {i['descriptor_error']}")
    if xin is None:
        log("XInput: not available")
    else:
        log("XInput: " + ", ".join(f"slot {s['slot']}={'CONNECTED' if s['connected'] else '-'}" for s in xin))
    return {"interfaces": infos, "xinput": xin, "xinput_present": bool(xin and any(s["connected"] for s in xin))}


def cmd_info(args, t: Transport, log: Log) -> dict:
    log("info: draining unsolicited reports for 0.3 s")
    unsolicited = collect(t, 0.3, log)
    cmds = [CMD_BASE_INFO, CMD_FW_INFO, CMD_REMOTE_INFO] + ([CMD_PING] if args.ping else [])
    exchanges = []
    for cmd in cmds:
        payload = ALLOWED_COMMANDS[cmd][2] or b""
        log(f"info: send 0x{cmd:02X} {ALLOWED_COMMANDS[cmd][0]}")
        t_tx = t.now()
        send_command(t, cmd, payload)
        replies = collect(t, args.wait_ms / 1000.0, log)
        exchanges.append({"cmd": f"0x{cmd:02X}", "name": ALLOWED_COMMANDS[cmd][0], "t": round(t_tx, 4),
                          "replies": replies})
        t.sleep(APP_WRITE_DELAY_MS / 1000.0)
    return {"unsolicited": unsolicited, "exchanges": exchanges}


def cmd_rumble(args, t: Transport, log: Log) -> dict:
    motors = list(MOTORS) + ["all"] if args.motor == "each" else [args.motor]
    steps = []
    with FeedbackGuard(t):
        if args.ping:
            send_command(t, CMD_PING, b"\x00\x10")
            collect(t, 0.1, log)
        for motor in motors:
            levels = motor_levels(motor, args.level)
            log(f"rumble: {motor:<5} levels {levels} for {args.ms} ms")
            start = t.now()
            end = start + args.ms / 1000.0
            writes = 0
            while True:
                send_vibrate(t, levels)
                writes += 1
                if args.refresh_ms <= 0 or t.now() + args.refresh_ms / 1000.0 >= end:
                    break
                t.sleep(args.refresh_ms / 1000.0)
            t.sleep(max(0.0, end - t.now()))
            send_vibrate(t, (0, 0, 0, 0))
            steps.append({"motor": motor, "levels": list(levels), "ms": args.ms, "writes": writes})
            replies = collect(t, args.gap_ms / 1000.0, log)
            steps[-1]["replies"] = replies
    return {"steps": steps}


def cmd_read(args, t: Transport, log: Log, seconds: float | None = None, test_mode: bool | None = None) -> dict:
    seconds = args.seconds if seconds is None else seconds
    test_mode = args.test_mode if test_mode is None else test_mode
    if t.dry_run:
        seconds = min(seconds, 0.25)
        log(f"[dry-run] read shortened to {seconds} s of virtual time")
    reports: list[dict] = []
    result: dict = {"seconds": seconds, "test_mode": test_mode, "poll_ms": args.poll_ms, "reports": reports}

    def run() -> None:
        polls = [CMD_TEST_DATA, CMD_TEST_DATA_EXT] if test_mode else [CMD_KEY_EVENT]
        period = (100 if test_mode else args.poll_ms) / 1000.0
        log(f"read: {seconds} s, polling {', '.join(f'0x{c:02X}' for c in polls) if period > 0 else 'nothing'}"
            f"{f' every {period * 1000:.0f} ms' if period > 0 else ''}")
        end = t.now() + seconds
        next_poll, k = t.now(), 0
        while t.now() < end:
            if period > 0 and t.now() >= next_poll:
                send_command(t, polls[k % len(polls)])
                k += 1
                next_poll += period
            data = t.read(5)
            if data:
                e = reply_entry(t, data, t.now())
                reports.append(e)
                log(f"  RX t={e['t']:9.4f} len={e['len']:3d} {e['hex']}  {fmt_decoded(e['decoded'])}")

    if test_mode:
        log("read: entering factory test mode 02 17 01 (there is no safe exit command; "
            "unplug / power-cycle the pad afterwards)")
        with FeedbackGuard(t):
            send_command(t, CMD_TEST_MODE, b"\x01")
            result["test_mode_ack"] = collect(t, 0.3, log)
            run()
        result["after"] = "UNPLUG or power-cycle the pad (and replug the dongle) to leave test mode"
        log("read: " + result["after"])
    else:
        run()
    kinds: dict[str, int] = {}
    for r in reports:
        key = r["hex"][:5]
        kinds[key] = kinds.get(key, 0) + 1
    result["counts_by_first_two_bytes"] = kinds
    log(f"read: {len(reports)} report(s); by first two bytes: {kinds}")
    return result


def cmd_trigger(args, t: Transport, log: Log, info: dict | None = None) -> dict:
    """One 0x56 effect (T1.4.4/T1.4.6), held while the user presses, then both sides cleared."""
    side = TRIGGER_SIDES[args.side]
    names = [p for p, _, _ in TRIGGER_EFFECTS[args.effect][1]]
    values = {p: getattr(args, p) for p in names if getattr(args, p, None) is not None}
    extra = [p for p in TRIGGER_DEFAULTS
             if not p.startswith("_") and getattr(args, p, None) is not None and p not in names]
    if extra:
        raise ForbiddenCommandError(f"{args.effect} takes no {', '.join(extra)}")
    payload = trigger_effect_payload(side, args.effect, **values)
    used = {p: payload[2 + i] for i, p in enumerate(names) if not p.startswith("_")}
    effect = build_packet(CMD_TRIGGER_EFFECT, payload, t.packet_len)  # validated here, before anything is sent
    result: dict = {"side": args.side, "effect": args.effect, "params": used, "packet": hexs(trim_packet(effect)),
                    "hold_s": args.hold_s, "refresh_ms": args.refresh_ms, "started": _dt.datetime.now().isoformat(timespec="seconds")}
    log(f"trigger: idle check {args.idle_s} s (nothing else may talk to the pad)")
    idle = collect(t, args.idle_s, log)
    if idle and not args.allow_traffic:
        raise OSError(f"{len(idle)} report(s) arrived without a request: another program (Betop's app?) "
                      "is using the pad. Close it, or pass --allow-traffic")
    rt_index = 12 + 4 + side  # 0x25 mapped block: LT at byte 16, RT at byte 17
    travel: list[dict] = []
    grip = args.grip_pulse
    result["grip_pulse"] = grip
    with FeedbackGuard(t) if grip else _null_guard(), TriggerEffectGuard(t):
        log(f"trigger: send {result['packet']}  ({args.side}, {args.effect}"
            + "".join(f", {p} {v}" for p, v in used.items()) + ")")
        t.send(effect)
        result["replies_after_send"] = collect(t, 0.3, log)
        log(f"trigger: hold {args.hold_s} s. PRESS AND RELEASE THE {args.side.upper()} TRIGGER, slowly, a few times")
        end = t.now() + args.hold_s
        next_poll, next_tick = t.now(), t.now()
        refresh = args.refresh_ms / 1000.0
        next_refresh = t.now() + refresh
        hold_start, next_grip, grip_on = t.now(), t.now(), None
        while t.now() < end:
            if grip and t.now() >= next_grip:  # 1 s on / 1 s off, re-sent every 200 ms while on
                on = int(t.now() - hold_start) % 2 == 0
                if on != grip_on:
                    log(f"    grips {'ON' if on else 'off'}")
                    grip_on = on
                send_vibrate(t, (grip, grip, 0, 0) if on else (0, 0, 0, 0))
                next_grip += 0.2
            if refresh > 0 and t.now() >= next_refresh:
                t.send(effect)  # the same validated packet, re-sent
                next_refresh += refresh
            if t.now() >= next_tick:
                log(f"    {max(0, round(end - t.now()))} s left")
                next_tick += 1.0
            if t.now() >= next_poll:
                send_command(t, CMD_KEY_EVENT)
                next_poll += 0.1
            data = t.read(5)
            if not data:
                continue
            e = reply_entry(t, data, t.now())
            if data[:2] == bytes([REPORT_ID, CMD_KEY_EVENT]) and len(data) > rt_index:
                travel.append({"t": e["t"], "value": data[rt_index]})
            else:
                log(f"  RX t={e['t']:9.4f} len={e['len']:3d} {e['hex']}  {fmt_decoded(e['decoded'])}")
    result["trigger_travel"] = travel
    if travel:
        values = [x["value"] for x in travel]
        result["travel_max"] = max(values)
        log(f"trigger: {args.side} trigger travel from 0x25, {len(values)} samples, max {max(values)} "
            f"(255 = fully pressed)")
    log("trigger: done. Power-cycle the pad, then check the trigger feels normal again.")
    if not t.dry_run and info is not None:
        when = _dt.datetime.now()
        name = capture_filename(f"{info['slug'] or 'unknown'}-trigger", info["connection"], when)
        path = repo_root() / "docs" / "protocol" / "captures" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        body = ("\n".join(log.lines) + "\n\n=== JSON ===\n"
                + json.dumps({**result, "device": info, "tx": t.tx}, indent=2, default=str) + "\n")
        path.write_bytes(body.encode("utf-8"))
        log(f"trigger: log written to {path}")
    return result


class ShoulderGuard:
    """Sends a strength-0 step to both shoulders on exit, Ctrl+C and atexit."""

    def __init__(self, t: Transport):
        self.t = t
        self.armed = False

    def __enter__(self):
        self.armed = True
        atexit.register(self.stop)
        return self

    def __exit__(self, *exc):
        self.stop()
        atexit.unregister(self.stop)
        return False

    def stop(self) -> None:
        if not self.armed:
            return
        self.armed = False
        for side in (0, 1):
            try:
                send_command(self.t, CMD_SHOULDER, shoulder_payload(side, [(0, 1)]))
            except Exception as e:  # noqa: BLE001 (still try the other side)
                self.t.log(f"  ! shoulder {side} stop failed: {e!r}")
            self.t.sleep(APP_WRITE_DELAY_MS / 1000.0)
        self.t.log("  stop sent: shoulder strength 0 on side 0 and side 1")


def cmd_shoulder(args, t: Transport, log: Log, info: dict | None = None) -> dict:
    """Play one shoulder Vibration timeline a few times (02 76 01 ...)."""
    side = SHOULDER_SIDES[args.side]
    try:
        steps = parse_shoulder_steps(args.steps)
    except ValueError as e:
        raise ForbiddenCommandError(f"--steps: {e} (format strength:time[,strength:time...])") from e
    packet = build_packet(CMD_SHOULDER, shoulder_payload(side, steps), t.packet_len)  # validated before sending
    result: dict = {"side": args.side, "steps": steps, "packet": hexs(trim_packet(packet)), "repeat": args.repeat}
    log(f"shoulder: idle check {args.idle_s} s (nothing else may talk to the pad)")
    idle = collect(t, args.idle_s, log)
    if idle and not args.allow_traffic:
        raise OSError(f"{len(idle)} report(s) arrived without a request: another program (Betop's app?) "
                      "is using the pad. Close it, or pass --allow-traffic")
    replies: list[dict] = []
    with FeedbackGuard(t), ShoulderGuard(t):
        for n in range(args.repeat):
            log(f"shoulder: play {n + 1}/{args.repeat}: {result['packet']}  ({args.side} shoulder, steps {steps})")
            t.send(packet)
            replies += collect(t, args.gap_ms / 1000.0, log)
    result["replies"] = replies
    log("shoulder: done. Which shoulder button (LB/RB) buzzed, if any?")
    if not t.dry_run and info is not None:
        when = _dt.datetime.now()
        name = capture_filename(f"{info['slug'] or 'unknown'}-shoulder", info["connection"], when)
        path = repo_root() / "docs" / "protocol" / "captures" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        body = ("\n".join(log.lines) + "\n\n=== JSON ===\n"
                + json.dumps({**result, "device": info, "tx": t.tx}, indent=2, default=str) + "\n")
        path.write_bytes(body.encode("utf-8"))
        log(f"shoulder: log written to {path}")
    return result


class PresetGuard:
    """Betop's own preset reset on exit, Ctrl+C and atexit: mode 2 + 无 (None) to side 0 and side 1."""

    def __init__(self, t: Transport):
        self.t = t
        self.armed = False

    def __enter__(self):
        self.armed = True
        atexit.register(self.stop)
        return self

    def __exit__(self, *exc):
        self.stop()
        atexit.unregister(self.stop)
        return False

    def stop(self) -> None:
        if not self.armed:
            return
        self.armed = False
        for side in (0, 1):
            try:
                send_command(self.t, CMD_SHOULDER, preset_payload(2, side, "none"))
            except Exception as e:  # noqa: BLE001 (still try the other side)
                self.t.log(f"  ! preset {side} reset failed: {e!r}")
            self.t.sleep(APP_WRITE_DELAY_MS / 1000.0)
        self.t.log("  stop sent: preset none (mode 2) on side 0 and side 1")


class PullEdge:
    """True once per trigger pull: travel rises past `high` after having been below `low`."""

    def __init__(self, low: int = 20, high: int = 60):
        self.low, self.high, self.ready = low, high, True

    def update(self, value: int) -> bool:
        if value <= self.low:
            self.ready = True
        elif value >= self.high and self.ready:
            self.ready = False
            return True
        return False


def cmd_preset(args, t: Transport, log: Log, info: dict | None = None) -> dict:
    """One of Betop's trigger presets (02 76 mode side ...), re-sent on each pull like Betop does."""
    side = TRIGGER_SIDES[args.side]
    packet = build_packet(CMD_SHOULDER, preset_payload(args.mode, side, args.preset), t.packet_len)  # validated
    follow = None
    if args.follow:  # Betop sends 0x56 Follow on the same trigger right after a preset (0x1402abae2)
        follow = build_packet(CMD_TRIGGER_EFFECT, trigger_effect_payload(
            side, "follow", start=0, strength=args.follow_strength, threshold=0, freq=args.follow_freq), t.packet_len)
    betop_name, steps = TRIGGER_PRESETS[args.preset]
    result: dict = {"side": args.side, "preset": args.preset, "betop_name": betop_name, "mode": args.mode,
                    "steps": steps, "packet": hexs(trim_packet(packet)), "hold_s": args.hold_s,
                    "follow_packet": hexs(trim_packet(follow)) if follow else None, "refresh_ms": args.refresh_ms,
                    "resend_on_pull": not args.no_resend, "started": _dt.datetime.now().isoformat(timespec="seconds")}
    log(f"preset: idle check {args.idle_s} s (nothing else may talk to the pad)")
    idle = collect(t, args.idle_s, log)
    if idle and not args.allow_traffic:
        raise OSError(f"{len(idle)} report(s) arrived without a request: another program (Betop's app?) "
                      "is using the pad. Close it, or pass --allow-traffic")
    index = 12 + 4 + side  # 0x25 mapped block: LT at byte 16, RT at byte 17
    travel: list[dict] = []
    sends: list[float] = []
    edge = PullEdge()

    def send_preset() -> None:
        t.send(packet)
        sends.append(round(t.now(), 4))
        if follow:
            t.sleep(APP_WRITE_DELAY_MS / 1000.0)
            t.send(follow)

    with TriggerEffectGuard(t), PresetGuard(t):
        log(f"preset: send {result['packet']}  ({args.side}, {args.preset}, mode {args.mode})")
        if follow:
            log(f"preset: then Follow {result['follow_packet']}  (strength {args.follow_strength}, "
                f"freq {args.follow_freq}), re-sent every {args.refresh_ms} ms")
        send_preset()
        result["replies_after_send"] = collect(t, 0.3, log)
        log(f"preset: hold {args.hold_s} s. PULL AND RELEASE THE {args.side.upper()} TRIGGER, a few times"
            + ("" if args.no_resend else " (the preset is re-sent on each pull, like Betop's app)"))
        end = t.now() + args.hold_s
        next_poll, next_tick = t.now(), t.now()
        refresh = args.refresh_ms / 1000.0
        next_refresh = t.now() + refresh
        while t.now() < end:
            if t.now() >= next_tick:
                log(f"    {max(0, round(end - t.now()))} s left")
                next_tick += 1.0
            if follow and refresh > 0 and t.now() >= next_refresh:
                t.send(follow)  # 0x56 expires after a few seconds unless re-sent
                next_refresh += refresh
            if t.now() >= next_poll:
                send_command(t, CMD_KEY_EVENT)
                next_poll += 0.05
            data = t.read(5)
            if not data:
                continue
            e = reply_entry(t, data, t.now())
            if data[:2] == bytes([REPORT_ID, CMD_KEY_EVENT]) and len(data) > index:
                travel.append({"t": e["t"], "value": data[index]})
                if edge.update(data[index]) and not args.no_resend:
                    send_preset()  # the same validated packets
                    log(f"    pull {len(sends) - 1}: re-sent")
            else:
                log(f"  RX t={e['t']:9.4f} len={e['len']:3d} {e['hex']}  {fmt_decoded(e['decoded'])}")
    result["sends"] = sends
    result["trigger_travel"] = travel
    if travel:
        result["travel_max"] = max(x["value"] for x in travel)
        log(f"preset: {args.side} trigger travel, {len(travel)} samples, max {result['travel_max']}; "
            f"{len(sends)} send(s)")
    log("preset: done. What did the trigger do on each pull? Does it feel normal again now?")
    if not t.dry_run and info is not None:
        when = _dt.datetime.now()
        name = capture_filename(f"{info['slug'] or 'unknown'}-preset", info["connection"], when)
        path = repo_root() / "docs" / "protocol" / "captures" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        body = ("\n".join(log.lines) + "\n\n=== JSON ===\n"
                + json.dumps({**result, "device": info, "tx": t.tx}, indent=2, default=str, ensure_ascii=False) + "\n")
        path.write_bytes(body.encode("utf-8"))
        log(f"preset: log written to {path}")
    return result


def _parse_int_list(text: str) -> list[int]:
    return [int(part, 0) for part in text.split(",") if part.strip()]


def cmd_gun_sweep(args, t: Transport, log: Log, info: dict | None = None, recorder_factory=None) -> dict:
    """Gun at a list of frequencies with silent gaps, recorded through the microphone and measured."""
    side = TRIGGER_SIDES[args.side]
    try:
        freqs = _parse_int_list(args.freqs)
    except ValueError as e:
        raise ForbiddenCommandError(f"--freqs: {e}") from e
    if not freqs:
        raise ForbiddenCommandError("--freqs: give at least one value")
    steps = [(f, build_packet(CMD_TRIGGER_EFFECT, trigger_effect_payload(
        side, "gun", start=args.start, strength=args.strength, start_strength=args.start_strength, freq=f),
        t.packet_len)) for f in freqs]  # every packet validated before anything is sent
    clear = build_packet(CMD_TRIGGER_EFFECT, trigger_effect_payload(side, "none"), t.packet_len)
    result: dict = {"side": args.side, "start": args.start, "strength": args.strength,
                    "start_strength": args.start_strength, "freqs": freqs, "step_s": args.step_s, "gap_s": args.gap_s,
                    "started": _dt.datetime.now().isoformat(timespec="seconds")}
    log(f"gun-sweep: idle check {args.idle_s} s (nothing else may talk to the pad)")
    idle = collect(t, args.idle_s, log)
    if idle and not args.allow_traffic:
        raise OSError(f"{len(idle)} report(s) arrived without a request: another program (Betop's app?) "
                      "is using the pad. Close it, or pass --allow-traffic")
    total = args.gap_s + len(steps) * (args.step_s + args.gap_s) + 2.0
    recorder = None
    camera = None
    if args.camera is not None and not args.no_record and not t.dry_run:
        try:
            import camera_rate  # noqa: PLC0415 (needs opencv-python + numpy in tools/.venv)
            camera = camera_rate.CameraRecorder(args.camera, exposure=args.exposure)
        except ImportError as e:
            raise OSError(f"--camera needs opencv-python and numpy: {e}") from e
        except camera_rate.CameraError as e:
            raise OSError(str(e)) from e
        log(f"gun-sweep: camera {args.camera}. A window opens for {args.aim_s:.0f} s: put the trigger inside the "
            "red box and light it well (a lamp or a phone torch)")
        brightness = camera.preview(args.aim_s)
        result["camera"] = {"index": args.camera, "exposure": args.exposure, "brightness": round(brightness, 1)}
        if brightness < 25:
            log(f"gun-sweep: WARNING: the picture is very dark (brightness {brightness:.0f}/255). More light, "
                "or a longer --exposure (e.g. -5), will help")
    if not args.no_record and not t.dry_run and args.mic != "none":
        import audio_rate  # noqa: PLC0415 (only needed when recording)
        try:
            device, device_name = audio_rate.pick_device(args.mic, audio_rate.list_input_devices())
        except audio_rate.MicError as e:
            raise OSError(str(e)) from e
        result["mic"] = device_name
        log(f"gun-sweep: recording from {device_name!r} (--mic to choose another)")
        recorder = (recorder_factory or audio_rate.MicRecorder)(total + 5.0, device=device)
    if recorder is not None and camera is not None:
        log("gun-sweep: recording sound and picture together")
    index = 12 + 4 + side
    if camera is not None and recorder is None:
        log(f"gun-sweep: PRESS THE {args.side.upper()} TRIGGER ABOUT HALFWAY AND HOLD IT GENTLY for the whole run "
            f"(about {round(total)} s), so it can move. Keep the pad and the camera still.")
    else:
        log(f"gun-sweep: PRESS THE {args.side.upper()} TRIGGER ALL THE WAY DOWN AND HOLD IT for the whole run "
            f"(about {round(total)} s). Keep the pad still, close to the microphone, and the room quiet.")
    for n in (3, 2, 1):
        log(f"    starting in {n}")
        t.sleep(1.0)
    segments: list[dict] = []

    def hold(seconds: float, packet: bytes | None) -> list[int]:
        travel: list[int] = []
        end = t.now() + seconds
        next_refresh, next_poll = t.now() + 0.5, t.now()
        while t.now() < end:
            if packet is not None and t.now() >= next_refresh:
                t.send(packet)  # 0x56 expires unless re-sent
                next_refresh += 0.5
            if t.now() >= next_poll:
                send_command(t, CMD_KEY_EVENT)
                next_poll += 0.1
            data = t.read(5)
            if data and data[:2] == bytes([REPORT_ID, CMD_KEY_EVENT]) and len(data) > index:
                travel.append(data[index])
        return travel

    with TriggerEffectGuard(t):
        if recorder is not None:
            recorder.start()
        if camera is not None:
            camera.start()
        t0 = t.now()
        base_travel = hold(args.gap_s, None)
        segments.append({"freq": None, "start": 0.0, "end": t.now() - t0, "travel": base_travel})
        for f, packet in steps:
            log(f"    freq {f}")
            s0 = t.now() - t0
            t.send(packet)
            travel = hold(args.step_s, packet)
            s1 = t.now() - t0
            t.send(clear)
            segments.append({"freq": f, "start": s0, "end": s1, "travel": travel})
            hold(args.gap_s, None)
        samples = recorder.stop() if recorder is not None else None
        frames = camera.stop() if camera is not None else None
    log("gun-sweep: done, trigger cleared. You can let go.")

    rows = []
    for seg in segments:
        travel = seg.pop("travel")
        row = {"freq": seg["freq"], "start": round(seg["start"], 3), "end": round(seg["end"], 3),
               "travel_min": min(travel) if travel else None}
        if samples is not None:
            import audio_rate  # noqa: PLC0415
            rate = recorder.rate
            a = int((seg["start"] + 0.5) * rate)  # skip the first 0.5 s of each step
            b = int(seg["end"] * rate)
            row.update(audio_rate.measure(samples[a:b], rate))
            try:
                row.update(audio_rate.spectrum_rates(samples[a:b], rate))
            except ImportError:  # numpy is only in tools/.venv
                pass
        if frames is not None:
            import camera_rate  # noqa: PLC0415
            row.update({f"cam_{k}": v for k, v in camera_rate.measure(frames, seg["start"] + 0.5, seg["end"]).items()})
        rows.append(row)
    result["steps"] = rows
    if frames is not None:
        log("  camera: freq |  fps | motion | kicks/s (conf) | trigger min")
        for r in rows:
            name = "quiet" if r["freq"] is None else f"{r['freq']:4d}"
            log(f"  {name:>5} | {r['cam_fps']:4.1f} | {r['cam_motion']:6.2f} | {r['cam_kicks_hz']:7.2f} ({r['cam_kicks_conf']:.2f}) "
                f"| {r['travel_min']}")
        log("gun-sweep: the camera can only count up to about half its fps; faster settings read as 0 or wrong")
    if samples is not None:
        log("  sound: freq | level dB | depth | kicks/s (conf) | pitch Hz (conf) | trigger min")
        for r in rows:
            name = "quiet" if r["freq"] is None else f"{r['freq']:4d}"
            log(f"  {name:>5} | {r['level_db']:8.1f} | {r['depth']:5.2f} | {r['kicks_hz']:7.2f} ({r['kicks_conf']:.2f}) "
                f"| {r['pitch_hz']:8.1f} ({r['pitch_conf']:.2f}) | {r['travel_min']}")
        if all("pulse_hz" in r for r in rows):
            log("  spectrum: freq | pulse Hz (share %) | tone Hz (share %)   [pulse = kicks; tone = buzz; "
                "share under ~0.4 % is noise]")
            for r in rows:
                name = "quiet" if r["freq"] is None else f"{r['freq']:4d}"
                log(f"  {name:>5} | {r['pulse_hz']:7.1f} ({r['pulse_share']:4.2f}) | {r['tone_hz']:7.1f} ({r['tone_share']:4.2f})")
        if max(r["level_db"] for r in rows) < -85:
            log("gun-sweep: WARNING: the recording is silent. Check that a microphone is connected and unmuted, "
                "and that Settings > Privacy & security > Microphone lets desktop apps use it.")
        if any(r["travel_min"] is not None and r["travel_min"] < 200 for r in rows if r["freq"] is not None):
            log("gun-sweep: note: the trigger was not fully held during some steps (trigger min < 200)")
    if not t.dry_run and info is not None:
        when = _dt.datetime.now()
        name = capture_filename(f"{info['slug'] or 'unknown'}-gunsweep", info["connection"], when)
        path = repo_root() / "docs" / "protocol" / "captures" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if samples is not None:
            import audio_rate  # noqa: PLC0415
            wav = path.with_suffix(".wav")
            audio_rate.write_wav(wav, samples, recorder.rate)
            result["wav"] = wav.name
            log(f"gun-sweep: audio written to {wav}")
        body = ("\n".join(log.lines) + "\n\n=== JSON ===\n"
                + json.dumps({**result, "device": info, "tx": t.tx}, indent=2, default=str) + "\n")
        path.write_bytes(body.encode("utf-8"))
        log(f"gun-sweep: log written to {path}")
    return result


class _null_guard:
    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


def cmd_rate(args, t: Transport, log: Log) -> dict:
    seconds = args.rate_seconds
    if t.dry_run:
        seconds = 0.004
        log("[dry-run] rate shortened to 4 virtual writes")
    lat: list[float] = []
    errors: list[str] = []
    with FeedbackGuard(t):
        t.record_tx = t.dry_run
        try:
            start = t.now()
            end = start + seconds
            i = 0
            while t.now() < end:
                v = args.rate_level_a if i % 2 == 0 else args.rate_level_b
                try:
                    lat.append(send_vibrate(t, (v, v, 0, 0)))
                except ForbiddenCommandError:
                    raise
                except Exception as e:  # noqa: BLE001 (count and continue)
                    errors.append(repr(e))
                i += 1
                if args.interval_ms > 0:
                    t.sleep(args.interval_ms / 1000.0)
            elapsed = t.now() - start
        finally:
            t.record_tx = True
    res = {
        "seconds": round(elapsed, 4), "writes": len(lat), "errors": len(errors),
        "error_samples": errors[:5], "interval_ms": args.interval_ms,
        "writes_per_s": round(len(lat) / elapsed, 1) if elapsed > 0 else None,
        "latency_ms_p50": None if not lat else round(percentile(lat, 50) * 1000, 3),
        "latency_ms_p99": None if not lat else round(percentile(lat, 99) * 1000, 3),
        "latency_ms_max": None if not lat else round(max(lat) * 1000, 3),
        "betop_app_pacing_ms": APP_WRITE_DELAY_MS,
    }
    log(f"rate: {res['writes']} writes in {res['seconds']} s = {res['writes_per_s']} /s, "
        f"p50 {res['latency_ms_p50']} ms, p99 {res['latency_ms_p99']} ms, max {res['latency_ms_max']} ms, "
        f"errors {res['errors']}")
    return res


def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


def cmd_capture(args, log: Log) -> dict:
    when = _dt.datetime.now()
    result: dict = {"tool": "betop_probe.py capture", "started": when.isoformat(timespec="seconds"),
                    "argv": sys.argv[1:]}
    log(f"=== capture started {result['started']} ===")
    log("=== list ===")
    result["list"] = cmd_list(args, log)
    try:
        t, info = open_transport(args, log)
    except (LookupError, OSError) as e:
        # Still save the listing: it is what tells us which interface to use.
        log(f"error: {e}")
        result["error"] = str(e)
        _write_capture(args, log, result, "unknown", "unknown", when)
        raise
    try:
        result["device"] = info
        log("=== info ===")
        result["info"] = cmd_info(args, t, log)
        log("=== read (do the physical steps from docs/protocol/captures/README.md NOW) ===")
        log("    sticks: full circles each; triggers: slow pull to max and release; every button incl. "
            "M1-M6; then rotate/tilt the pad")
        for n in range(3, 0, -1):
            log(f"    starting in {n} ...")
            t.sleep(1.0)
        result["read"] = cmd_read(args, t, log, seconds=args.seconds, test_mode=False)
        log("=== rate (the grips will buzz softly) ===")
        result["rate"] = cmd_rate(args, t, log)
        if args.test_mode:
            log("=== read in factory test mode (move the pad for gyro now) ===")
            result["read_test_mode"] = cmd_read(args, t, log, seconds=args.test_seconds, test_mode=True)
    except BaseException as e:  # Ctrl+C or I/O error mid-capture: keep what we have
        result["error"] = repr(e)
        _write_capture(args, log, result, info["slug"] or "unknown", info["connection"], when)
        raise
    finally:
        t.close()
    _write_capture(args, log, result, info["slug"] or "unknown", info["connection"], when)
    return result


def _write_capture(args, log: Log, result: dict, slug: str, connection: str, when: _dt.datetime) -> None:
    path = repo_root() / "docs" / "protocol" / "captures" / capture_filename(slug, connection, when)
    result["file"] = str(path)
    if args.dry_run:
        log(f"[dry-run] would write {path}")
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    body = "\n".join(log.lines) + "\n\n=== JSON ===\n" + json.dumps(result, indent=2, default=str) + "\n"
    path.write_text(body, encoding="utf-8")
    log(f"capture written to {path}")


# --------------------------------------------------------------------------- CLI

def byte_value(s: str) -> int:
    v = int(s, 0)
    if not 0 <= v <= 255:
        raise argparse.ArgumentTypeError("must be 0..255")
    return v


def pid_value(s: str) -> int:
    v = int(s, 16) if not s.lower().startswith("0x") else int(s, 0)
    if not 0 <= v <= 0xFFFF:
        raise argparse.ArgumentTypeError("PID is 16-bit")
    return v


def packet_len_value(s: str) -> int:
    v = int(s, 0)
    if not 8 <= v <= 1024:
        raise argparse.ArgumentTypeError("packet length must be 8..1024 (includes the report ID)")
    return v


def build_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--json", action="store_true", help="print a JSON result on stdout (log goes to stderr)")
    common.add_argument("--device", help="interface index from `list`, or a HID path")
    common.add_argument("--pid", type=pid_value, help="only consider this PID (hex); in --dry-run, the PID to pretend")
    common.add_argument("--dry-run", action="store_true", help="print the packets, open nothing, need no `hid`")
    common.add_argument("--packet-len", type=packet_len_value,
                        help="total bytes per packet incl. report ID (default: from the report descriptor, else 64)")
    common.add_argument("--write-mode", choices=("output", "feature"), default="output",
                        help="output report (hid_write, default) or feature report")
    common.add_argument("--ping", action="store_true",
                        help="also send ping 02 21 00 10 (the app's keepalive) in info/rumble")
    common.add_argument("--wait-ms", type=int, default=300, help="info: how long to collect replies per command")

    p = argparse.ArgumentParser(
        prog="betop_probe.py",
        description="Safe probe for BEITONG KP70 / KP70 6D (VID 0x20BC). Flash and MAC commands "
                    "are impossible to send. Close betopgame.exe / aipan70.exe / newAIPan.exe first.",
        epilog="examples:\n  betop_probe.py list\n  betop_probe.py rumble --motor trigL --level 96 --ms 500\n"
               "  betop_probe.py read --seconds 20\n  betop_probe.py capture --test-mode\n"
               "  betop_probe.py rumble --dry-run\n  betop_probe.py trigger --side right --effect race --strength 20",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="command", required=True)

    sp = sub.add_parser("list", parents=[common], help="list 0x20BC HID interfaces and XInput slots")
    sp.add_argument("--no-descriptor", action="store_true", help="do not open interfaces to read report descriptors")

    sub.add_parser("info", parents=[common], help="send 0x15 base, 0x55 fw, 0x18 remote info; dump replies")

    sp = sub.add_parser("rumble", parents=[common], help="drive motors; always ends with vibrate 0 + reset")
    sp.add_argument("--motor", choices=list(MOTORS) + ["all", "each"], default="each",
                    help="one motor, all four, or each in turn then all (default)")
    sp.add_argument("--level", type=byte_value, default=128, help="0..255 (default 128)")
    sp.add_argument("--ms", type=int, default=1000, help="hold time per step (default 1000)")
    sp.add_argument("--refresh-ms", type=int, default=200, help="re-send period while holding, 0 = once")
    sp.add_argument("--gap-ms", type=int, default=400, help="pause between steps (default 400)")

    def add_read_opts(sp, seconds_default):
        sp.add_argument("--seconds", type=float, default=seconds_default, help="read duration")
        sp.add_argument("--poll-ms", type=int, default=100, help="poll 0x25 key event every N ms, 0 = off")
        sp.add_argument("--test-mode", action="store_true",
                        help="enter factory test mode 02 17 01 and poll 0x35/0x45 (replug the pad afterwards)")

    sp = sub.add_parser("read", parents=[common], help="dump input reports for N seconds")
    add_read_opts(sp, 10.0)

    def add_rate_opts(sp):
        sp.add_argument("--rate-seconds", type=float, default=5.0, help="rate test duration")
        sp.add_argument("--interval-ms", type=float, default=0.0, help="sleep between writes, 0 = flat out")
        sp.add_argument("--rate-level-a", type=byte_value, default=16)
        sp.add_argument("--rate-level-b", type=byte_value, default=32)

    sp = sub.add_parser("rate", parents=[common], help="max sustained vibrate write rate and latency")
    add_rate_opts(sp)

    sp = sub.add_parser("trigger", parents=[common],
                        help="one 0x56 trigger effect (none/race/gun/shot/follow), then clear both triggers")
    sp.add_argument("--side", choices=list(TRIGGER_SIDES), default="right")
    sp.add_argument("--effect", choices=list(TRIGGER_EFFECTS), default="race")
    for param in (p for p in TRIGGER_DEFAULTS if not p.startswith("_")):
        ranges = sorted({f"{n} {lo}..{hi}" for n, (_, ps) in TRIGGER_EFFECTS.items()
                         for p, lo, hi in ps if p == param})
        sp.add_argument(f"--{param.replace('_', '-')}", dest=param, type=byte_value, default=None,
                        help=f"{'; '.join(ranges)} (default {TRIGGER_DEFAULTS[param]})")
    sp.add_argument("--hold-s", type=float, default=10.0, help="seconds to hold the effect (default 10)")
    sp.add_argument("--grip-pulse", type=byte_value, default=0,
                    help="also pulse both grip motors at this level, 1 s on / 1 s off, during the hold (0 = off)")
    sp.add_argument("--refresh-ms", type=int, default=0,
                    help="re-send the same effect every N ms during the hold, 0 = once (default)")
    sp.add_argument("--idle-s", type=float, default=0.5, help="idle check before sending (default 0.5)")
    sp.add_argument("--allow-traffic", action="store_true",
                    help="send even if other reports arrive during the idle check")

    sp = sub.add_parser("shoulder", parents=[common],
                        help="play a shoulder (LB/RB) vibration timeline, 02 76 01 ..., a few times")
    sp.add_argument("--side", choices=list(SHOULDER_SIDES), default="left")
    sp.add_argument("--steps", default="160:20",
                    help=f"strength:time[,strength:time...], up to {SHOULDER_STEPS_MAX} steps, strength "
                         f"0..{SHOULDER_STRENGTH_MAX}, time 1..{SHOULDER_TIME_MAX} (default 160:20, from Betop's configs)")
    sp.add_argument("--repeat", type=int, default=4, help="how many times to play it (default 4)")
    sp.add_argument("--gap-ms", type=int, default=1200, help="pause after each play (default 1200)")
    sp.add_argument("--idle-s", type=float, default=0.5, help="idle check before sending (default 0.5)")
    sp.add_argument("--allow-traffic", action="store_true",
                    help="send even if other reports arrive during the idle check")

    sp = sub.add_parser("preset", parents=[common],
                        help="one of Betop's trigger presets, 02 76 mode side ..., byte for byte, then Betop's reset")
    sp.add_argument("--side", choices=list(TRIGGER_SIDES), default="right")
    sp.add_argument("--preset", choices=list(TRIGGER_PRESETS), default="pistol",
                    help="Betop's named presets (default pistol)")
    sp.add_argument("--mode", type=int, choices=TRIGGER_PRESET_MODES, default=4,
                    help="sub-command byte: 4 = how Betop sends active presets (default), 2 = how it sends none")
    sp.add_argument("--hold-s", type=float, default=15.0, help="seconds to keep testing (default 15)")
    sp.add_argument("--no-resend", action="store_true", help="send once only, not again on each pull")
    sp.add_argument("--follow", action="store_true",
                    help="also put the trigger in 0x56 Follow after each preset send, as Betop does")
    sp.add_argument("--follow-strength", type=byte_value, default=100, help="Follow strength 1..100 (default 100, Betop's)")
    sp.add_argument("--follow-freq", type=byte_value, default=50, help="Follow freq 1..99 (default 50, Betop's)")
    sp.add_argument("--refresh-ms", type=int, default=500,
                    help="with --follow, re-send Follow every N ms, 0 = only with the preset (default 500)")
    sp.add_argument("--idle-s", type=float, default=0.5, help="idle check before sending (default 0.5)")
    sp.add_argument("--allow-traffic", action="store_true",
                    help="send even if other reports arrive during the idle check")

    sp = sub.add_parser("gun-sweep", parents=[common],
                        help="0x56 Gun at several frequencies, recorded through the microphone and measured")
    sp.add_argument("--side", choices=list(TRIGGER_SIDES), default="right")
    sp.add_argument("--freqs", default="1,3,6,10,15,20,30,45,60,70,87,100",
                    help="comma-separated freq values 0..100 (default: 1,3,6,10,15,20,30,45,60,70,87,100)")
    sp.add_argument("--strength", type=byte_value, default=60, help="Gun intensity 1..100 (default 60)")
    sp.add_argument("--start-strength", dest="start_strength", type=byte_value, default=5,
                    help="Gun start force 0..100 (default 5, Betop's Vibration preset)")
    sp.add_argument("--start", type=byte_value, default=0, help="start position 0..100 (default 0)")
    sp.add_argument("--step-s", type=float, default=3.0, help="seconds per frequency (default 3)")
    sp.add_argument("--gap-s", type=float, default=1.0, help="silent seconds between steps (default 1)")
    sp.add_argument("--no-record", action="store_true", help="do not use the microphone")
    sp.add_argument("--camera", type=int, default=None, metavar="INDEX",
                    help="also film the trigger (DroidCam: 0, laptop camera: 1). Needs opencv-python")
    sp.add_argument("--exposure", type=float, default=None,
                    help="fixed camera exposure, log2 seconds; the laptop camera needs -6 for 30 fps (default: automatic)")
    sp.add_argument("--aim-s", type=float, default=12.0, help="seconds of live preview to aim the camera (default 12)")
    sp.add_argument("--mic", default="auto",
                    help="input device: auto (DroidCam, else the first non-virtual device; default), default, "
                         "none, an index, or part of its name, e.g. DroidCam")
    sp.add_argument("--idle-s", type=float, default=0.5, help="idle check before sending (default 0.5)")
    sp.add_argument("--allow-traffic", action="store_true",
                    help="send even if other reports arrive during the idle check")

    sp = sub.add_parser("capture", parents=[common],
                        help="list + info + read + rate, saved to docs/protocol/captures/")
    add_read_opts(sp, 30.0)
    add_rate_opts(sp)
    sp.add_argument("--test-seconds", type=float, default=15.0, help="test-mode read duration")
    return p


def _install_signal_handlers() -> None:
    def to_kbi(signum, frame):  # noqa: ARG001
        raise KeyboardInterrupt
    for name in ("SIGBREAK", "SIGTERM"):
        sig = getattr(signal, name, None)
        if sig is not None:
            try:
                signal.signal(sig, to_kbi)
            except (ValueError, OSError):
                pass


def main(argv: list[str] | None = None, stdout=None) -> int:
    args = build_parser().parse_args(argv)
    out = stdout or sys.stdout
    log = Log(args.json, stream=(sys.stderr if args.json else out))
    _install_signal_handlers()
    result: dict = {"command": args.command, "dry_run": args.dry_run}
    rc = 0
    t = None
    try:
        if args.command == "list":
            result.update(cmd_list(args, log))
        elif args.command == "capture":
            result.update(cmd_capture(args, log))
        else:
            t, info = open_transport(args, log)
            result["device"] = info
            if args.command == "trigger":
                result.update(cmd_trigger(args, t, log, info))
            elif args.command == "shoulder":
                result.update(cmd_shoulder(args, t, log, info))
            elif args.command == "preset":
                result.update(cmd_preset(args, t, log, info))
            elif args.command == "gun-sweep":
                result.update(cmd_gun_sweep(args, t, log, info))
            else:
                fn = {"info": cmd_info, "rumble": cmd_rumble, "read": cmd_read, "rate": cmd_rate}[args.command]
                result.update(fn(args, t, log))
    except KeyboardInterrupt:
        log("interrupted (stop packets were sent by the guard if motors were active)")
        result["interrupted"] = True
        rc = 130
    except (LookupError, OSError, ForbiddenCommandError) as e:
        log(f"error: {e}")
        result["error"] = str(e)
        rc = 2
    finally:
        if t is not None:
            result["tx"] = t.tx
            t.close()
    if args.json:
        print(json.dumps(result, indent=2, default=str), file=out)
    return rc


if __name__ == "__main__":
    sys.exit(main())
