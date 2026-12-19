import math
import random
import unittest

import audio_rate as ar

RATE = 8000


def pulse_train(hz: float, seconds: float = 3.0, carrier: float = 180.0, duty: float = 0.4, noise: float = 300.0):
    rnd = random.Random(1)
    out = []
    for i in range(int(seconds * RATE)):
        t = i / RATE
        on = (t * hz) % 1.0 < duty
        v = (8000 * math.sin(2 * math.pi * carrier * t) if on else 0.0) + rnd.uniform(-noise, noise)
        out.append(int(v))
    return out


class MeasureTest(unittest.TestCase):
    def check_kicks(self, hz):
        m = ar.measure(pulse_train(hz))
        self.assertAlmostEqual(m["kicks_hz"], hz, delta=max(0.3, hz * 0.05), msg=f"{hz}/s read as {m}")
        self.assertGreater(m["kicks_conf"], 0.5)

    def test_slow_kicks(self):
        for hz in (2, 3, 6, 10):
            self.check_kicks(hz)

    def test_faster_kicks(self):
        for hz in (15, 25, 33):
            self.check_kicks(hz)

    def test_does_not_halve_the_rate(self):
        self.check_kicks(12)

    def test_pitch_of_a_buzz(self):
        for hz in (60, 90, 180):
            tone = [int(8000 * math.sin(2 * math.pi * hz * i / RATE)) for i in range(2 * RATE)]
            m = ar.measure(tone)
            self.assertAlmostEqual(m["pitch_hz"], hz, delta=hz * 0.03, msg=str(m))
            self.assertLess(m["kicks_conf"], 0.3)  # steady: no kicks

    def test_noise_floor_has_no_rate(self):
        rnd = random.Random(3)
        hiss = [rnd.choice((-1, 0, 0, 1)) for _ in range(2 * RATE)]
        m = ar.measure(hiss)
        self.assertEqual((m["kicks_hz"], m["pitch_hz"]), (0.0, 0.0))

    def test_silence(self):
        m = ar.measure([0] * RATE)
        self.assertEqual((m["kicks_hz"], m["pitch_hz"]), (0.0, 0.0))
        self.assertLess(m["level_db"], -100)


try:
    import numpy  # noqa: F401
    HAVE_NUMPY = True
except ImportError:
    HAVE_NUMPY = False


@unittest.skipUnless(HAVE_NUMPY, "numpy only in tools/.venv")
class SpectrumTest(unittest.TestCase):
    def test_kick_rate_with_harmonics(self):
        for hz in (2.2, 8.3, 14.4, 23.0):
            m = ar.spectrum_rates(pulse_train(hz, seconds=2.5))
            self.assertAlmostEqual(m["pulse_hz"], hz, delta=0.3, msg=str(m))

    def test_buzz_tone(self):
        tone = [int(6000 * math.sin(2 * math.pi * 46.6 * i / RATE)) for i in range(int(2.5 * RATE))]
        self.assertAlmostEqual(ar.spectrum_rates(tone)["tone_hz"], 46.6, delta=0.3)

    def test_silence(self):
        self.assertEqual(ar.spectrum_rates([0] * (2 * RATE))["pulse_hz"], 0.0)


class PickDeviceTest(unittest.TestCase):
    DEVICES = [(0, "Voicemeeter Out B1 (VB-Audio Vo"), (1, "Voicemeeter Out A5 (VB-Audio Vo"),
               (3, "Headset (WF-1000XM5)"), (4, "Voicemeeter Out B2 (VB-Audio Vo")]

    def test_auto_skips_virtual_channels(self):
        self.assertEqual(ar.pick_device("auto", self.DEVICES), (3, "Headset (WF-1000XM5)"))
        self.assertEqual(ar.pick_device("auto", self.DEVICES[:2])[0], ar.WAVE_MAPPER)

    def test_auto_prefers_droidcam_even_though_it_is_virtual(self):
        devices = self.DEVICES + [(9, "Microphone (DroidCam Virtual Au")]
        self.assertEqual(ar.pick_device("auto", devices)[0], 9)

    def test_by_index_name_and_default(self):
        self.assertEqual(ar.pick_device("1", self.DEVICES)[0], 1)
        self.assertEqual(ar.pick_device("wf-1000", self.DEVICES)[0], 3)
        self.assertEqual(ar.pick_device("default", self.DEVICES)[0], ar.WAVE_MAPPER)
        with self.assertRaises(ar.MicError):
            ar.pick_device("webcam", self.DEVICES)


if __name__ == "__main__":
    unittest.main()
