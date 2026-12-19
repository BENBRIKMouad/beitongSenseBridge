"""Offline tests for betop_probe.py (no device, no `hid` module needed).

Run: python -m unittest tools/test_betop_probe.py -v   (or: python -m pytest tools)
"""
import io
import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import betop_probe as bp  # noqa: E402


class FakeDevice:
    """Stands in for hid.device(): records every write that reaches it."""

    def __init__(self):
        self.writes = []
        self.features = []

    def write(self, data):
        self.writes.append(bytes(data))
        return len(data)

    def send_feature_report(self, data):
        self.features.append(bytes(data))
        return len(data)

    def read(self, size, timeout_ms):
        return []

    def close(self):
        pass


def quiet_log():
    return bp.Log(False, stream=io.StringIO())


class DenyListTest(unittest.TestCase):
    MUST_DENY = (0x31, 0x32, 0x33, 0x27, 0x37,  # T1.3 brief
                 0x13, 0x23,                     # saveAppConfig / reloadAppConfig per kp70c.js
                 0x14, 0x34, 0x0F)               # firmware update: bootloader entry, image verify

    def test_deny_list_contains_required_opcodes(self):
        for cmd in self.MUST_DENY:
            self.assertIn(cmd, bp.DENIED_COMMANDS)

    def test_deny_list_matches_js_op_sub_encoding(self):
        self.assertEqual(bp.cmd_byte(0x3, 0x1), 0x13)  # saveAppConfig
        self.assertEqual(bp.cmd_byte(0x3, 0x2), 0x23)  # reloadAppConfig
        self.assertEqual(bp.cmd_byte(0x3, 0x3), 0x33)  # setRestoreFW
        self.assertEqual(bp.cmd_byte(0x7, 0x2), 0x27)  # setMac
        self.assertEqual(bp.cmd_byte(0x7, 0x3), 0x37)  # setTargetMac
        self.assertEqual(bp.cmd_byte(0x1, 0x3), 0x31)  # exitMode

    def test_denied_and_allowed_are_disjoint(self):
        self.assertFalse(set(bp.DENIED_COMMANDS) & set(bp.ALLOWED_COMMANDS))

    def test_send_raises_before_any_write_hid_output(self):
        dev = FakeDevice()
        t = bp.HidTransport(dev, 64, "output", quiet_log())
        for cmd in self.MUST_DENY:
            for payload in (b"", bytes(4), bytes(range(1, 7))):
                pkt = bytes([0x02, cmd]) + payload
                pkt += bytes(64 - len(pkt))
                with self.assertRaises(bp.ForbiddenCommandError):
                    t.send(pkt)
        self.assertEqual(dev.writes, [])
        self.assertEqual(t.tx, [])

    def test_send_raises_before_any_write_feature_mode(self):
        dev = FakeDevice()
        t = bp.HidTransport(dev, 64, "feature", quiet_log())
        for cmd in self.MUST_DENY:
            with self.assertRaises(bp.ForbiddenCommandError):
                t.send(bytes([0x02, cmd]) + bytes(62))
        self.assertEqual(dev.features, [])

    def test_io_layer_rechecks_even_if_send_is_bypassed(self):
        dev = FakeDevice()
        t = bp.HidTransport(dev, 64, "output", quiet_log())
        with self.assertRaises(bp.ForbiddenCommandError):
            t._io_write(bytes([0x02, 0x33]) + bytes(62))
        self.assertEqual(dev.writes, [])

    def test_build_packet_refuses_denied(self):
        for cmd in self.MUST_DENY:
            with self.assertRaises(bp.ForbiddenCommandError):
                bp.build_packet(cmd)

    def test_only_allow_list_passes_for_every_byte(self):
        passed = set()
        for cmd in range(256):
            spec = bp.ALLOWED_COMMANDS.get(cmd)
            payload = (spec[2] if spec and spec[2] is not None else bytes(spec[1] if spec else 0))
            if cmd == 0x76:  # all zeros is refused there (sub-command must be 01): use the stop step
                payload = bp.shoulder_payload(0, [(0, 1)])
            pkt = bytes([0x02, cmd]) + payload
            pkt += bytes(64 - len(pkt))
            try:
                bp.assert_packet_allowed(pkt)
                passed.add(cmd)
            except bp.ForbiddenCommandError:
                pass
        self.assertEqual(passed, set(bp.ALLOWED_COMMANDS))

    def test_brief_nibble_swapped_bytes_are_refused(self):
        for cmd in (0x51, 0x52, 0x53, 0x54, 0x81):
            with self.assertRaises(bp.ForbiddenCommandError):
                bp.assert_packet_allowed(bytes([0x02, cmd]) + bytes(62))

    def test_wrong_report_id_or_trailing_garbage_refused(self):
        with self.assertRaises(bp.ForbiddenCommandError):
            bp.assert_packet_allowed(bytes([0x01, 0x16]) + bytes(62))
        bad = bytearray(bp.build_packet(0x15))
        bad[40] = 0x33
        with self.assertRaises(bp.ForbiddenCommandError):
            bp.assert_packet_allowed(bytes(bad))
        with self.assertRaises(bp.ForbiddenCommandError):  # test mode payload is fixed
            bp.assert_packet_allowed(bytes([0x02, 0x17, 0x02]) + bytes(61))

    def test_no_raw_send_subcommand(self):
        sub = next(a for a in bp.build_parser()._actions if a.dest == "command")
        self.assertEqual(set(sub.choices), {"list", "info", "rumble", "read", "rate", "capture", "trigger", "shoulder",
                                            "preset", "gun-sweep"})


class ShoulderTest(unittest.TestCase):
    @staticmethod
    def pkt(*body):
        p = bytes([0x02, 0x76, *body])
        return p + bytes(64 - len(p))

    def test_allowed(self):
        bp.assert_packet_allowed(self.pkt(1, 0, 1, 160, 20))
        bp.assert_packet_allowed(self.pkt(1, 1, 3, 200, 10, 0, 5, 100, 50))
        bp.assert_packet_allowed(self.pkt(1, 0, 1, 0, 1))  # the stop step

    def test_refused(self):
        bad = (
            (2, 0, 1, 160, 20),           # trigger-preset sub-commands
            (0, 0, 1, 160, 20),
            (1, 2, 1, 160, 20),           # side
            (1, 0, 0),                    # no steps
            (1, 0, 11, *([10, 10] * 10)), # more than 10 steps
            (1, 0, 1, 201, 20),           # strength above the probe cap
            (1, 0, 1, 160, 0),            # time 0
            (1, 0, 1, 160, 51),           # time above the cap
            (1, 0, 1, 160, 20, 5, 5),     # data past the step count
            (1, 0, 10, *([10, 10] * 10), 1),  # anything after the 23-byte payload
        )
        for body in bad:
            with self.assertRaises(bp.ForbiddenCommandError, msg=str(body)):
                bp.assert_packet_allowed(self.pkt(*body))

    def test_parse_and_payload(self):
        self.assertEqual(bp.parse_shoulder_steps("200:10, 100:10"), [(200, 10), (100, 10)])
        self.assertEqual(bp.shoulder_payload(1, [(160, 20)])[:5], bytes([1, 1, 1, 160, 20]))
        with self.assertRaises(ValueError):
            bp.parse_shoulder_steps(",".join(["1:1"] * 11))

    def test_dry_run_plays_then_stops_both_sides(self):
        r = json.loads(TriggerEffectTest._run("shoulder", "--dry-run", "--json", "--pid", "5173",
                                              "--repeat", "2", "--gap-ms", "10", "--idle-s", "0"))
        tx = [e["hex"][:20] for e in r["tx"]]  # the first 7 bytes; the rest is zero padding
        self.assertEqual(tx[:2], ["02 76 01 00 01 A0 14"] * 2)
        self.assertEqual(tx[-5:], ["02 76 01 00 01 00 01", "02 76 01 01 01 00 01",
                                   "02 16 00 00 00 00", "02 16 00 00 00 00", "02 36"])
        self.assertTrue(all(set(e["hex"][21:]) <= {"0", " "} for e in r["tx"] if e["hex"].startswith("02 76")))

    def test_bad_steps_refused_before_sending(self):
        r = json.loads(TriggerEffectTest._run("shoulder", "--dry-run", "--json", "--pid", "5173",
                                              "--steps", "250:20", "--idle-s", "0"))
        self.assertIn("strength", r["error"])
        self.assertEqual(r.get("tx", []), [])


class TriggerPresetTest(unittest.TestCase):
    @staticmethod
    def pkt(*body):
        p = bytes([0x02, 0x76, *body])
        return p + bytes(64 - len(p))

    def test_bodies_are_betops_bytes(self):
        # Replayed from btGameCenterDet 0x1401de880 (count, then count x 3-byte steps, 31 bytes).
        self.assertEqual(bp.preset_body("pistol")[:4], bytes([1, 0x09, 0x96, 0x03]))
        self.assertEqual(bp.preset_body("none")[:4], bytes([1, 0x00, 0x64, 0x01]))
        self.assertEqual(bp.preset_body("machine-gun")[:25],
                         bytes([8] + [9, 100, 3, 0, 100, 1] * 4))
        self.assertEqual(bp.preset_body("charge-gun")[:19],
                         bytes([6, 22, 30, 2, 22, 50, 3, 22, 80, 5, 22, 120, 8, 22, 170, 10, 22, 230, 20]))
        for name in bp.TRIGGER_PRESETS:
            body = bp.preset_body(name)
            self.assertEqual(len(body), 31)
            self.assertFalse(any(body[1 + 3 * body[0]:]), name)
        self.assertEqual(len(bp.TRIGGER_PRESETS), 12)

    def test_payload(self):
        p = bp.preset_payload(4, 1, "pistol")
        self.assertEqual(len(p), 33)
        self.assertEqual(p[:6], bytes([4, 1, 1, 0x09, 0x96, 0x03]))

    def test_allowed(self):
        for mode in (2, 4):
            for side in (0, 1):
                for name in bp.TRIGGER_PRESETS:
                    bp.assert_packet_allowed(self.pkt(*bp.preset_payload(mode, side, name)))

    def test_refused(self):
        pistol = list(bp.preset_payload(4, 1, "pistol"))
        bad = [
            [3] + pistol[1:], [5] + pistol[1:], [0] + pistol[1:], [6] + pistol[1:],  # modes Betop never sends
            [4, 2] + pistol[2:],                                                        # side
            pistol[:4] + [0x97] + pistol[5:],                                           # one byte off a preset
            pistol[:6] + [9] + pistol[7:],                                              # data past the count
            pistol + [1],                                                               # past the 35-byte packet
            [4, 1] + [0] * 31,                                                          # all-zero body
        ]
        for body in bad:
            with self.assertRaises(bp.ForbiddenCommandError, msg=str(body[:8])):
                bp.assert_packet_allowed(self.pkt(*body))

    def test_shoulder_still_refuses_bytes_after_its_payload(self):
        body = list(bp.shoulder_payload(0, [(160, 20)])) + [0] * 10
        body[30] = 1  # inside the 33-byte 0x76 payload, past the 23-byte shoulder form
        with self.assertRaises(bp.ForbiddenCommandError):
            bp.assert_packet_allowed(self.pkt(*body))

    def test_pull_edge(self):
        edge = bp.PullEdge()
        seen = [edge.update(v) for v in (0, 10, 80, 200, 90, 30, 10, 100, 255, 5)]
        self.assertEqual(seen, [False, False, True, False, False, False, False, True, False, False])

    def test_dry_run_sends_preset_then_betops_clear(self):
        r = json.loads(TriggerEffectTest._run("preset", "--dry-run", "--json", "--pid", "5173",
                                              "--preset", "pistol", "--hold-s", "0.2", "--idle-s", "0"))
        tx = [e["hex"][:23] for e in r["tx"] if not e["hex"].startswith("02 25")]
        self.assertEqual(tx[0], "02 76 04 01 01 09 96 03")
        self.assertEqual(tx[-4:], ["02 76 02 00 01 00 64 01", "02 76 02 01 01 00 64 01",
                                   "02 56 00 00 00 00 00 00", "02 56 01 00 00 00 00 00"])
        self.assertEqual(r["packet"][:23], "02 76 04 01 01 09 96 03")

    def test_follow_pairs_each_preset_send_with_betops_follow(self):
        r = json.loads(TriggerEffectTest._run("preset", "--dry-run", "--json", "--pid", "5173", "--preset", "pistol",
                                              "--follow", "--hold-s", "0.2", "--idle-s", "0"))
        tx = [e["hex"][:29] for e in r["tx"] if not e["hex"].startswith("02 25")]
        self.assertEqual(tx[:2], ["02 76 04 01 01 09 96 03 00 00",   # the preset, then Follow as Betop sends it
                                  "02 56 01 04 00 64 00 32 00 00"])
        self.assertEqual(r["follow_packet"][:29], "02 56 01 04 00 64 00 32 00 00")
        self.assertEqual(tx[-4:-2], ["02 76 02 00 01 00 64 01 00 00", "02 76 02 01 01 00 64 01 00 00"])

    def test_follow_refresh_resends_follow(self):
        r = json.loads(TriggerEffectTest._run("preset", "--dry-run", "--json", "--pid", "5173", "--preset", "pistol",
                                              "--follow", "--follow-strength", "1", "--refresh-ms", "100",
                                              "--hold-s", "0.35", "--idle-s", "0"))
        follows = [e for e in r["tx"] if e["hex"].startswith("02 56 01 04 00 01 00 32")]
        self.assertGreaterEqual(len(follows), 3)

    def test_mode_option(self):
        r = json.loads(TriggerEffectTest._run("preset", "--dry-run", "--json", "--pid", "5173", "--mode", "2",
                                              "--side", "left", "--preset", "sniper", "--hold-s", "0.1",
                                              "--idle-s", "0"))
        self.assertEqual(r["tx"][0]["hex"][:17], "02 76 02 00 04 0A")


class GunSweepTest(unittest.TestCase):
    def test_dry_run_steps_through_each_freq_and_clears(self):
        r = json.loads(TriggerEffectTest._run("gun-sweep", "--dry-run", "--json", "--pid", "5174", "--freqs", "6,87",
                                              "--step-s", "0.6", "--gap-s", "0.2", "--idle-s", "0"))
        tx = [e["hex"][:29] for e in r["tx"] if e["hex"].startswith("02 56")]
        gun6, gun87, none = "02 56 01 02 00 3C 05 06 00 00", "02 56 01 02 00 3C 05 57 00 00", "02 56 01 00 00 00 00 00 00 00"
        self.assertEqual(tx[0], gun6)
        self.assertIn(gun87, tx)
        self.assertLess(tx.index(none), tx.index(gun87))      # cleared between steps
        self.assertEqual(tx[-2:], ["02 56 00 00 00 00 00 00 00 00", none])  # guard clears both at the end
        self.assertEqual([s["freq"] for s in r["steps"]], [None, 6, 87])

    def test_out_of_range_freq_refused_before_sending(self):
        r = json.loads(TriggerEffectTest._run("gun-sweep", "--dry-run", "--json", "--pid", "5174", "--freqs", "6,101",
                                              "--idle-s", "0"))
        self.assertIn("freq", r["error"])
        self.assertEqual(r.get("tx", []), [])


class TriggerEffectTest(unittest.TestCase):
    @staticmethod
    def pkt(*body):
        p = bytes([0x02, 0x56, *body])
        return p + bytes(64 - len(p))

    def test_allowed_effects(self):
        for body in ((0, 0), (1, 0), (1, 1, 0, 20), (0, 1, 100, 1), (1, 1, 50, 70),
                     (1, 2, 0, 30, 30, 20), (1, 2, 10, 70, 0, 99),       # gun
                     (1, 3, 0, 30, 30), (0, 3, 60, 5, 0),                 # shot
                     (1, 4, 0, 30, 0, 20), (1, 4, 80, 1, 2, 99),          # follow
                     (1, 4, 0, 30, 1, 99, 0, 1),                          # follow + followVibration
                     (1, 4, 0, 100, 0, 50), (1, 4, 0, 1, 0, 50),
                     (1, 2, 0, 90, 5, 87), (1, 1, 32, 100), (1, 3, 20, 75, 16)):  # Betop's Vibration, Lock, Sniper         # Betop's Follow next to presets
            bp.assert_packet_allowed(self.pkt(*body))

    def test_refused_effects(self):
        bad = (
            (2, 0),                    # side other than 0/1
            (0xFF, 0),
            (1, 5, 1),                 # Multiple and unknown types
            (1, 6),
            (1, 0, 1),                 # None with a parameter
            (1, 1, 0, 0),              # Race strength 0
            (1, 1, 0, 101),            # strength above Betop's 100
            (1, 2, 0, 101, 0, 20),
            (1, 4, 0, 101, 0, 20),     # follow strength above Betop's 100
            (1, 1, 101, 20),           # start above 100
            (1, 2, 0, 30, 101, 20),    # gun start_strength above 100
            (1, 2, 0, 30, 30, 101),    # freq above 100
            (1, 3, 0, 30, 101),        # shot range above 100
            (1, 4, 0, 30, 3, 20),      # follow threshold above 2
            (1, 4, 0, 30, 0, 0),       # follow freq 0
            (1, 4, 0, 30, 1, 99, 0, 2),  # followVibration is a flag: 0 or 1
            (1, 4, 0, 30, 1, 99, 1, 1),  # the byte before it stays 0
            (1, 1, 0, 20, 0, 1),       # no other type takes the flag
            (1, 2, 0, 30, 30, 20, 0, 1),
            (1, 1, 0, 20, 1, 0),       # damp bytes (meaning unknown)
            (1, 1, 0, 20, 0, 1),
            (1, 2, 0, 30, 30, 20, 1),  # gun damp byte
            (1, 3, 0, 30, 30, 0, 0, 1),
            (1, 4, 0, 30, 0, 20, 0, 0, 1),  # anything after the 8-byte payload
        )
        for body in bad:
            with self.assertRaises(bp.ForbiddenCommandError, msg=str(body)):
                bp.assert_packet_allowed(self.pkt(*body))

    def test_payload_builder(self):
        self.assertEqual(bp.trigger_effect_payload(1, "race", start=0, strength=20), bytes([1, 1, 0, 20, 0, 0, 0, 0]))
        self.assertEqual(bp.trigger_effect_payload(0, "none"), bytes(8))
        self.assertEqual(bp.trigger_effect_payload(1, "gun", strength=30, start_strength=10, freq=5),
                         bytes([1, 2, 0, 30, 10, 5, 0, 0]))
        with self.assertRaises(bp.ForbiddenCommandError):
            bp.build_packet(0x56, bp.trigger_effect_payload(1, "race", strength=101))
        with self.assertRaises(ValueError):
            bp.trigger_effect_payload(1, "race", freq=3)

    def test_follow_vibration_flag_is_the_last_byte(self):
        self.assertEqual(bp.trigger_effect_payload(1, "follow", strength=60, threshold=1, freq=99, follow_vibration=1),
                         bytes([1, 4, 0, 60, 1, 99, 0, 1]))
        r = json.loads(TriggerEffectTest._run("trigger", "--dry-run", "--json", "--pid", "5174",
                                              "--effect", "race", "--follow-vibration", "1"))
        self.assertIn("race takes no follow_vibration", r["error"])

    def test_grip_pulse_stops_grips_and_clears_triggers(self):
        r = json.loads(TriggerEffectTest._run("trigger", "--dry-run", "--json", "--pid", "5174", "--effect", "follow",
                                              "--grip-pulse", "100", "--hold-s", "2.5", "--idle-s", "0"))
        tx = [e["hex"] for e in r["tx"]]
        self.assertIn("02 16 64 64 00 00", tx)
        self.assertIn("02 16 00 00 00 00", tx)
        # triggers cleared first (inner guard), then grips stopped and reset (outer guard)
        self.assertEqual(tx[-5:], ["02 56 00 00 00 00 00 00 00 00", "02 56 01 00 00 00 00 00 00 00",
                                   "02 16 00 00 00 00", "02 16 00 00 00 00", "02 36"])

    def test_cli_refuses_parameter_the_effect_does_not_take(self):
        r = json.loads(TriggerEffectTest._run("trigger", "--dry-run", "--json", "--pid", "5174",
                                              "--effect", "race", "--freq", "3"))
        self.assertIn("race takes no freq", r["error"])
        self.assertFalse(any(e["hex"].startswith("02 56") for e in r.get("tx", [])))

    @staticmethod
    def _run(*argv):
        out = io.StringIO()
        with unittest.mock.patch("sys.stderr", io.StringIO()):
            bp.main(list(argv), stdout=out)
        return out.getvalue()

    def test_guard_clears_both_sides_on_interrupt(self):
        t = bp.DryRunTransport(64, "output", quiet_log())
        with self.assertRaises(KeyboardInterrupt):
            with bp.TriggerEffectGuard(t):
                bp.send_command(t, 0x56, bp.trigger_effect_payload(1, "race", start=0, strength=20))
                raise KeyboardInterrupt
        self.assertEqual([e["hex"] for e in t.tx],
                         ["02 56 01 01 00 14 00 00 00 00", "02 56 00 00 00 00 00 00 00 00", "02 56 01 00 00 00 00 00 00 00"])


class PacketTest(unittest.TestCase):
    def test_vibrate_packet(self):
        pkt = bp.build_packet(0x16, bp.vibrate_payload(1, 2, 3, 4), 64)
        self.assertEqual(len(pkt), 64)
        self.assertEqual(pkt[:6], bytes([0x02, 0x16, 1, 2, 3, 4]))
        self.assertEqual(pkt[6:], bytes(58))

    def test_vibrate_range(self):
        with self.assertRaises(ValueError):
            bp.vibrate_payload(256, 0, 0, 0)

    def test_fixed_packets(self):
        self.assertEqual(bp.build_packet(0x36, b"", 8), bytes([2, 0x36, 0, 0, 0, 0, 0, 0]))
        self.assertEqual(bp.build_packet(0x17, b"\x01", 4), bytes([2, 0x17, 1, 0]))
        self.assertEqual(bp.build_packet(0x21, b"\x00\x10", 4), bytes([2, 0x21, 0, 0x10]))
        self.assertEqual(bp.cmd_byte(0x5, 0x1), 0x15)
        self.assertEqual(bp.cmd_byte(0x8, 0x1), 0x18)
        self.assertEqual(bp.cmd_byte(0x6, 0x1), 0x16)

    def test_too_long(self):
        with self.assertRaises(ValueError):
            bp.build_packet(0x16, bytes(4), 4)

    def test_motor_levels(self):
        self.assertEqual(bp.motor_levels("gripL", 9), (9, 0, 0, 0))
        self.assertEqual(bp.motor_levels("trigR", 9), (0, 0, 0, 9))
        self.assertEqual(bp.motor_levels("all", 9), (9, 9, 9, 9))

    def test_trim_packet(self):
        self.assertEqual(bp.trim_packet(bp.build_packet(0x16, bytes(4))), bytes([2, 0x16, 0, 0, 0, 0]))
        self.assertEqual(bp.trim_packet(bp.build_packet(0x21, b"\x00\x10")), bytes([2, 0x21, 0, 0x10]))


class ModelTest(unittest.TestCase):
    def test_pid_table(self):
        self.assertEqual(bp.model_for_pid(0x5173)["slug"], "KP70C")
        self.assertEqual(bp.model_for_pid(0x5173)["connection"], "wired")
        d = bp.model_for_pid(0x5174)
        self.assertEqual((d["slug"], d["connection"], d["pad_pid"]), ("KP70C", "dongle", 0x5173))
        self.assertEqual(bp.model_for_pid(0x5130)["slug"], "KP70")
        self.assertEqual(bp.model_for_pid(0x518B)["slug"], "KP70C1")
        self.assertEqual(bp.model_for_pid(0x519E)["slug"], "KP70C4")
        self.assertIsNone(bp.model_for_pid(0x1234))

    def test_select_prefers_vendor_usage_page(self):
        infos = [
            {"index": 0, "path": "a", "vid": bp.VID, "pid": 0x5173, "model": "BTP-KP70C",
             "usage_page": 0x01, "usage": 0x05},
            {"index": 1, "path": "b", "vid": bp.VID, "pid": 0x5173, "model": "BTP-KP70C",
             "usage_page": 0x00FF, "usage": 0x03},
            {"index": 2, "path": "c", "vid": bp.VID, "pid": 0x5130, "model": "BTP-KP70A",
             "usage_page": 0x00FF, "usage": 0x03},
        ]
        self.assertEqual(bp.select_interface(infos, None, None)["index"], 1)
        self.assertEqual(bp.select_interface(infos, None, 0x5130)["index"], 2)
        self.assertEqual(bp.select_interface(infos, "0", None)["index"], 0)
        self.assertEqual(bp.select_interface(infos, "c", None)["index"], 2)
        with self.assertRaises(LookupError):
            bp.select_interface(infos, "9", None)
        with self.assertRaises(LookupError):
            bp.select_interface([], None, None)

    def test_select_never_falls_back_to_gamepad_collection(self):
        # Real KP70C dongle, 2026-12-19: the gamepad collection (0001:0005) is listed first and
        # has no output report; picking it made every write fail.
        infos = [
            {"index": 0, "path": "a", "vid": bp.VID, "pid": 0x5174, "model": "BTP-KP70C",
             "usage_page": 0x0001, "usage": 0x0005},
            {"index": 3, "path": "d", "vid": bp.VID, "pid": 0x5174, "model": "BTP-KP70C",
             "usage_page": 0x00FF, "usage": 0x0003},
        ]
        self.assertEqual(bp.select_interface(infos, None, None)["index"], 3)
        with self.assertRaises(LookupError):
            bp.select_interface(infos[:1], None, None)

    def test_capture_filename(self):
        import datetime
        when = datetime.datetime(2026, 11, 26, 22, 5, 9)
        self.assertEqual(bp.capture_filename("KP70C", "dongle", when), "KP70C-dongle-20261126-220509.txt")


class DescriptorTest(unittest.TestCase):
    def test_vendor_descriptor(self):
        desc = bytes([
            0x06, 0x00, 0xFF,  # Usage Page (Vendor 0xFF00)
            0x09, 0x01,        # Usage 1
            0xA1, 0x01,        # Collection (Application)
            0x85, 0x02,        #   Report ID 2
            0x75, 0x08,        #   Report Size 8
            0x95, 0x3F,        #   Report Count 63
            0x09, 0x01, 0x81, 0x02,  # Input
            0x09, 0x01, 0x91, 0x02,  # Output
            0x85, 0x03, 0x95, 0x07,
            0x09, 0x01, 0xB1, 0x02,  # Feature, ID 3, 7 bytes
            0xC0,
        ])
        r = bp.parse_report_descriptor(desc)
        self.assertEqual(r["input"], {2: 64})
        self.assertEqual(r["output"], {2: 64})
        self.assertEqual(r["feature"], {3: 8})
        self.assertEqual(bp.packet_len_from_descriptor(r, "output"), 64)
        self.assertIsNone(bp.packet_len_from_descriptor(r, "feature"))

    def test_no_report_id(self):
        desc = bytes([0x75, 0x08, 0x95, 0x20, 0x91, 0x02])
        self.assertEqual(bp.parse_report_descriptor(desc)["output"], {0: 32})


class DecodeTest(unittest.TestCase):
    def test_base_info(self):
        d = bytes([2, 0x15, 87, 0, 0x21, 0, 0, 0x34, 0x12, 0xFF, 0x00]) + bytes(53)
        r = bp.decode_reply(d)
        self.assertEqual((r["kind"], r["battery_level"], r["charge_state"], r["panel"], r["panel_mask"]),
                         ("base_info", 87, 1, 0x1234, 0x00FF))

    def test_fw_info(self):
        r = bp.decode_reply(bytes([2, 0x55, 1, 2, 3, 9]) + bytes(58))
        self.assertEqual((r["kind"], r["fw"], r["fw_conn"]), ("fw_info", "1.2.3", 9))
        self.assertEqual(bp.decode_reply(bytes([2, 0x18, 4, 5, 6]))["fw"], "4.5.6")

    def test_test_data_signed(self):
        d = bytearray(64)
        d[0:2] = bytes([2, 0x35])
        d[2:4] = (-5 & 0xFFFF).to_bytes(2, "little")
        d[12:14] = (4000).to_bytes(2, "little")
        r = bp.decode_reply(bytes(d))
        self.assertEqual(r["kind"], "test_data")
        self.assertEqual(r["gyr"][0], -5)
        self.assertEqual(r["acc"][2], 4000)

    def test_unknown_and_foreign(self):
        self.assertEqual(bp.decode_reply(bytes([2, 0x99]))["kind"], "unknown")
        self.assertIsNone(bp.decode_reply(bytes([1, 0x15])))

    def test_percentile(self):
        self.assertEqual(bp.percentile([3, 1, 2, 4], 50), 2)
        self.assertEqual(bp.percentile(list(range(1, 101)), 99), 99)
        self.assertIsNone(bp.percentile([], 50))


class CliTest(unittest.TestCase):
    def parse(self, *argv):
        return bp.build_parser().parse_args(list(argv))

    def test_rumble_options(self):
        a = self.parse("rumble", "--motor", "trigL", "--level", "0x40", "--ms", "250", "--json", "--dry-run")
        self.assertEqual((a.motor, a.level, a.ms, a.json, a.dry_run), ("trigL", 64, 250, True, True))

    def test_bad_values(self):
        for argv in (["rumble", "--level", "256"], ["rumble", "--motor", "nope"],
                     ["info", "--packet-len", "2"], ["raw", "02", "33"]):
            with self.assertRaises(SystemExit):
                with unittest.mock.patch("sys.stderr", io.StringIO()):
                    self.parse(*argv)

    def test_pid_parsing(self):
        self.assertEqual(self.parse("info", "--pid", "5174").pid, 0x5174)
        self.assertEqual(self.parse("info", "--pid", "0x512F").pid, 0x512F)

    def run_json(self, *argv):
        out = io.StringIO()
        with unittest.mock.patch("sys.stderr", io.StringIO()):
            rc = bp.main(list(argv), stdout=out)
        self.assertEqual(rc, 0)
        return json.loads(out.getvalue())

    def test_dry_run_rumble_always_ends_with_stop(self):
        r = self.run_json("rumble", "--dry-run", "--json", "--ms", "100", "--level", "200")
        tx = [e["hex"] for e in r["tx"]]
        self.assertEqual(tx[-3:], ["02 16 00 00 00 00", "02 16 00 00 00 00", "02 36"])
        self.assertIn("02 16 C8 00 00 00", tx)
        self.assertIn("02 16 00 00 00 C8", tx)
        self.assertIn("02 16 C8 C8 C8 C8", tx)

    def test_dry_run_info(self):
        r = self.run_json("info", "--dry-run", "--json")
        self.assertEqual([e["hex"] for e in r["tx"]], ["02 15", "02 55", "02 18"])

    def test_dry_run_read_test_mode(self):
        r = self.run_json("read", "--dry-run", "--json", "--test-mode")
        tx = [e["hex"] for e in r["tx"]]
        self.assertEqual(tx[0], "02 17 01")
        self.assertIn("02 35", tx)
        self.assertIn("02 45", tx)
        self.assertEqual(tx[-1], "02 36")
        self.assertNotIn("02 13", tx)

    def test_dry_run_rate(self):
        r = self.run_json("rate", "--dry-run", "--json")
        self.assertEqual(r["writes"], 4)
        self.assertEqual(r["tx"][-1]["hex"], "02 36")

    def test_dry_run_capture_writes_nothing(self):
        r = self.run_json("capture", "--dry-run", "--json", "--pid", "5174", "--test-mode")
        self.assertTrue(r["file"].endswith(".txt"))
        self.assertIn("KP70C-dongle-", r["file"])
        self.assertFalse(Path(r["file"]).exists())

    def test_guard_stops_on_interrupt(self):
        t = bp.DryRunTransport(64, "output", quiet_log())
        with self.assertRaises(KeyboardInterrupt):
            with bp.FeedbackGuard(t):
                bp.send_vibrate(t, (255, 255, 255, 255))
                raise KeyboardInterrupt
        self.assertEqual([e["hex"] for e in t.tx][-3:], ["02 16 00 00 00 00", "02 16 00 00 00 00", "02 36"])


VENDOR_DESC = bytes([0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02, 0x75, 0x08, 0x95, 0x3F,
                     0x09, 0x01, 0x81, 0x02, 0x09, 0x01, 0x91, 0x02, 0xC0])


class FakeHidModule:
    """Minimal stand-in for the `hid` package: one KP70C wired vendor interface."""

    def __init__(self, devices):
        self.devices = devices
        self.opened = []

    def enumerate(self, vid=0, pid=0):
        return [d for d in self.devices if d["vendor_id"] == vid]

    def device(self):
        mod = self

        class Dev(FakeDevice):
            def __init__(self):
                super().__init__()
                self.replies = [bytes([2, 0x55, 1, 2, 3, 0]) + bytes(58)]

            def open_path(self, path):
                mod.opened.append(self)

            def get_report_descriptor(self):
                return list(VENDOR_DESC)

            def read(self, size, timeout_ms):
                return list(self.replies.pop(0)) if self.replies else []

        return Dev()


def fake_kp70c():
    return {"vendor_id": 0x20BC, "product_id": 0x5173, "path": b"\\\\?\\hid#vid_20bc&pid_5173&mi_03",
            "interface_number": 3, "usage_page": 0x00FF, "usage": 3, "product_string": "KP70C",
            "manufacturer_string": "BETOP", "serial_number": "", "release_number": 0x100}


class FakeHidEndToEndTest(unittest.TestCase):
    def run_main(self, fake, *argv):
        out = io.StringIO()
        with unittest.mock.patch.object(bp, "import_hid", return_value=fake), \
                unittest.mock.patch("sys.stderr", io.StringIO()):
            rc = bp.main(list(argv), stdout=out)
        return rc, json.loads(out.getvalue())

    def test_rumble_via_hid_transport_stops_motors(self):
        fake = FakeHidModule([fake_kp70c()])
        rc, r = self.run_main(fake, "rumble", "--motor", "trigL", "--level", "77", "--ms", "20",
                              "--refresh-ms", "0", "--gap-ms", "5", "--json")
        self.assertEqual(rc, 0)
        self.assertEqual(r["device"]["packet_len"], 64)
        self.assertEqual(r["device"]["packet_len_source"], "report descriptor")
        writes = fake.opened[-1].writes
        self.assertTrue(all(len(w) == 64 for w in writes))
        self.assertEqual(writes[0][:6], bytes([2, 0x16, 0, 0, 77, 0]))
        self.assertEqual([w[:2] for w in writes[-3:]], [b"\x02\x16", b"\x02\x16", b"\x02\x36"])
        self.assertEqual(writes[-2][2:6], bytes(4))
        self.assertEqual(r["steps"][0]["replies"][0]["decoded"]["fw"], "1.2.3")

    def test_info_and_list(self):
        fake = FakeHidModule([fake_kp70c()])
        rc, r = self.run_main(fake, "info", "--json", "--wait-ms", "20")
        self.assertEqual(rc, 0)
        self.assertEqual([e["hex"] for e in r["tx"]], ["02 15", "02 55", "02 18"])
        rc, r = self.run_main(fake, "list", "--json")
        self.assertEqual(r["interfaces"][0]["slug"], "KP70C")
        self.assertEqual(r["interfaces"][0]["reports"]["output"], {"2": 64})  # JSON keys are strings

    def test_trigger_sends_effect_then_clears_and_saves_log(self):
        import tempfile
        fake = FakeHidModule([fake_kp70c()])
        make_device = fake.device

        def quiet_device():  # no unsolicited reply, so the idle check passes
            d = make_device()
            d.replies = []
            return d

        fake.device = quiet_device
        with tempfile.TemporaryDirectory() as tmp:
            with unittest.mock.patch.object(bp, "repo_root", return_value=Path(tmp)):
                rc, r = self.run_main(fake, "trigger", "--hold-s", "0.2", "--idle-s", "0.05", "--json")
            self.assertEqual(rc, 0)
            writes = [w for w in fake.opened[-1].writes if w[1] == 0x56]
            self.assertEqual([w[:8] for w in writes],
                             [bytes([2, 0x56, 1, 1, 0, 20, 0, 0]), bytes([2, 0x56, 0, 0, 0, 0, 0, 0]),
                              bytes([2, 0x56, 1, 0, 0, 0, 0, 0])])
            self.assertEqual(len(list((Path(tmp) / "docs" / "protocol" / "captures").glob("KP70C-trigger-wired-*.txt"))), 1)

    def test_trigger_refresh_resends_the_same_effect(self):
        r = json.loads(self._dry("trigger", "--dry-run", "--json", "--pid", "5174",
                                 "--hold-s", "1", "--refresh-ms", "250", "--idle-s", "0"))
        effects = [e["hex"] for e in r["tx"] if e["hex"].startswith("02 56 01 01")]
        self.assertGreaterEqual(len(effects), 4)
        self.assertEqual(set(effects), {"02 56 01 01 00 14 00 00 00 00"})
        self.assertEqual([e["hex"] for e in r["tx"]][-2:], ["02 56 00 00 00 00 00 00 00 00", "02 56 01 00 00 00 00 00 00 00"])

    @staticmethod
    def _dry(*argv):
        out = io.StringIO()
        with unittest.mock.patch("sys.stderr", io.StringIO()):
            bp.main(list(argv), stdout=out)
        return out.getvalue()

    def test_trigger_aborts_if_another_program_talks_to_the_pad(self):
        fake = FakeHidModule([fake_kp70c()])  # one unsolicited 0x55 reply arrives during the idle check
        rc, r = self.run_main(fake, "trigger", "--hold-s", "0.2", "--idle-s", "0.05", "--json")
        self.assertEqual(rc, 2)
        self.assertIn("another program", r["error"])
        self.assertFalse(any(w[1] == 0x56 for w in fake.opened[-1].writes))

    def test_capture_without_device_still_saves_listing(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            with unittest.mock.patch.object(bp, "repo_root", return_value=Path(tmp)):
                rc, r = self.run_main(FakeHidModule([]), "capture", "--json")
            self.assertEqual(rc, 2)
            files = list((Path(tmp) / "docs" / "protocol" / "captures").glob("unknown-unknown-*.txt"))
            self.assertEqual(len(files), 1)
            self.assertIn("=== JSON ===", files[0].read_text(encoding="utf-8"))


import unittest.mock  # noqa: E402

if __name__ == "__main__":
    unittest.main()
