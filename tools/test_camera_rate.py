"""Run with tools/.venv (needs numpy): tools\\.venv\\Scripts\\python.exe -m unittest test_camera_rate"""
import math
import random
import unittest

try:
    import numpy as np
except ImportError:  # pragma: no cover
    np = None

import camera_rate as cr


def synthetic(kick_hz: float, fps: float = 30.0, seconds: float = 4.0, jitter: float = 0.002):
    """A bright bar that jumps 3 px for 40 % of each kick period, as a trigger kicking would."""
    rnd = random.Random(2)
    frames = []
    for k in range(int(seconds * fps)):
        t = k / fps + rnd.uniform(-jitter, jitter)
        img = np.full((120, 160), 40, dtype=np.uint8)
        shift = 3 if (t * kick_hz) % 1.0 < 0.4 else 0
        img[50:70, 60 + shift:100 + shift] = 220
        img = np.clip(img.astype(np.int16) + np.random.default_rng(k).integers(-3, 4, img.shape), 0, 255).astype(np.uint8)
        frames.append((t, img))
    return frames


@unittest.skipIf(np is None, "numpy not installed (use tools/.venv)")
class CameraMeasureTest(unittest.TestCase):
    def test_counts_slow_kicks(self):
        for hz in (1.0, 2.0, 4.0, 6.0):
            m = cr.measure(synthetic(hz), 0.0, 4.0)
            self.assertAlmostEqual(m["kicks_hz"], hz, delta=max(0.15, hz * 0.06), msg=f"{hz}/s read as {m}")
            self.assertGreater(m["kicks_conf"], 0.4)

    def test_counts_up_to_half_the_frame_rate(self):
        m = cr.measure(synthetic(10.0), 0.0, 4.0)
        self.assertAlmostEqual(m["kicks_hz"], 10.0, delta=0.6, msg=str(m))

    def test_still_picture_has_no_rate(self):
        frames = [(k / 30, np.full((120, 160), 90, dtype=np.uint8)) for k in range(120)]
        m = cr.measure(frames, 0.0, 4.0)
        self.assertEqual(m["kicks_hz"], 0.0)
        self.assertAlmostEqual(m["fps"], 30.0, delta=0.5)

    def test_noise_has_no_rate(self):
        for seed in range(5):
            rng = np.random.default_rng(seed)
            frames = [(k / 30, rng.integers(80, 100, (120, 160)).astype(np.uint8)) for k in range(120)]
            self.assertEqual(cr.measure(frames, 0.0, 4.0)["kicks_hz"], 0.0)

    def test_counts_with_uneven_frame_times(self):
        m = cr.measure(synthetic(3.0, fps=15.0, jitter=0.01), 0.0, 4.0)
        self.assertAlmostEqual(m["kicks_hz"], 3.0, delta=0.2, msg=str(m))

    def test_resample(self):
        self.assertEqual(cr.resample([0.0, 1.0], [0.0, 10.0], 4.0), [0.0, 2.5, 5.0, 7.5, 10.0])


if __name__ == "__main__":
    unittest.main()
