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

    def test_silence(self):
        m = ar.measure([0] * RATE)
        self.assertEqual((m["kicks_hz"], m["pitch_hz"]), (0.0, 0.0))
        self.assertLess(m["level_db"], -100)


if __name__ == "__main__":
    unittest.main()
