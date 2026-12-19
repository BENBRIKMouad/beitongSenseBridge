"""Webcam capture and kick-rate measurement for trigger tests (needs opencv-python and numpy).

CameraRecorder grabs frames on a thread, keeps a small grey copy of the centre of each frame with
its timestamp, and nothing else (no video is written). motion_rate() turns the frames into a
movement signal (how far each frame is from the window's median frame) and finds its strongest
repetition with a Fourier transform on the real frame times. A camera at f fps can only count
up to about f/2 kicks a second; faster vibration aliases or blurs.
"""
from __future__ import annotations

import threading
import time

KEEP_SIZE = (160, 120)  # grey thumbnail kept per frame (about 19 KB)
CENTRE = 0.6            # keep the middle 60 % of the picture
MIN_SHARE = 0.5         # periodic kicks score ~1.0, pure camera noise 0.1-0.25


class CameraError(OSError):
    pass


class CameraRecorder:
    def __init__(self, index: int = 0, fps: int = 30, exposure: float | None = None, gain: float | None = None):
        import cv2  # noqa: PLC0415
        self.cv2 = cv2
        self.cap = cv2.VideoCapture(index, cv2.CAP_MSMF)  # DroidCam only opens through Media Foundation
        if not self.cap.isOpened():
            self.cap = cv2.VideoCapture(index, cv2.CAP_DSHOW)
        if not self.cap.isOpened():
            raise CameraError(f"camera {index} did not open. Is another app using it? Try --camera with another index")
        self.cap.set(cv2.CAP_PROP_FOURCC, cv2.VideoWriter_fourcc(*"MJPG"))
        self.cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
        self.cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
        self.cap.set(cv2.CAP_PROP_FPS, fps)
        if exposure is not None:  # the laptop camera needs a fixed short exposure (-6) to reach 30 fps
            self.cap.set(cv2.CAP_PROP_AUTO_EXPOSURE, 0.25)
            self.cap.set(cv2.CAP_PROP_EXPOSURE, exposure)
        if gain is not None:
            self.cap.set(cv2.CAP_PROP_GAIN, gain)
        self.frames: list[tuple[float, object]] = []
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self.started_at: float | None = None

    def _small(self, frame):
        cv2 = self.cv2
        h, w = frame.shape[:2]
        dy, dx = int(h * (1 - CENTRE) / 2), int(w * (1 - CENTRE) / 2)
        grey = cv2.cvtColor(frame[dy:h - dy, dx:w - dx], cv2.COLOR_BGR2GRAY)
        return cv2.resize(grey, KEEP_SIZE, interpolation=cv2.INTER_AREA)

    def preview(self, seconds: float, title: str = "Aim at the trigger, then wait") -> float:
        """Live window for aiming. Returns the mean brightness (0-255) of the last frame."""
        cv2 = self.cv2
        end = time.perf_counter() + seconds
        brightness = 0.0
        while time.perf_counter() < end:
            ok, frame = self.cap.read()
            if not ok:
                continue
            brightness = float(frame.mean())
            h, w = frame.shape[:2]
            dy, dx = int(h * (1 - CENTRE) / 2), int(w * (1 - CENTRE) / 2)
            shown = frame.copy()
            cv2.rectangle(shown, (dx, dy), (w - dx, h - dy), (0, 0, 255), 2)
            left = max(0, round(end - time.perf_counter()))
            cv2.putText(shown, f"Trigger inside the red box. Light it well. {left} s", (10, 25),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 0, 255), 2)
            cv2.imshow(title, shown)
            cv2.waitKey(1)
        cv2.destroyAllWindows()
        cv2.waitKey(1)
        return brightness

    def _run(self) -> None:
        while not self._stop.is_set():
            ok, frame = self.cap.read()
            if ok:
                self.frames.append((time.perf_counter() - self.started_at, self._small(frame)))

    def start(self) -> None:
        self.frames.clear()
        self.started_at = time.perf_counter()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> list[tuple[float, object]]:
        self._stop.set()
        if self._thread:
            self._thread.join(timeout=2.0)
        self.cap.release()
        return self.frames


def motion_signal(frames: list[tuple[float, object]]) -> tuple[list[float], list[float]]:
    """(times, movement): movement[k] = mean |frame k - the window's per-pixel median frame|.

    Measuring against the median (the trigger's usual position) gives one pulse per kick; plain
    frame-to-frame differences would pulse twice (out and back) and double the rate.
    """
    import numpy as np  # noqa: PLC0415
    stack = np.stack([f for _, f in frames]).astype(np.int16)
    reference = np.median(stack, axis=0)
    values = np.mean(np.abs(stack - reference), axis=(1, 2))
    return [t for t, _ in frames], [float(v) for v in values]


def dominant_rate(times: list[float], values: list[float], lo_hz: float, hi_hz: float,
                  step_hz: float = 0.02) -> tuple[float, float]:
    """(frequency, share) of the strongest component between lo_hz and hi_hz.

    A direct Fourier transform on the real timestamps, so uneven frame timing and periods that are not
    a whole number of frames are fine. share = that peak's power / the total power in the band.
    """
    import numpy as np  # noqa: PLC0415
    if len(values) < 8 or hi_hz <= lo_hz:
        return 0.0, 0.0
    t = np.asarray(times)
    x = np.asarray(values) - np.mean(values)
    if not np.any(x):
        return 0.0, 0.0
    freqs = np.arange(lo_hz, hi_hz, step_hz)
    power = np.abs(np.exp(-2j * np.pi * np.outer(freqs, t)) @ x) ** 2
    k = int(np.argmax(power))
    # A square-ish kick train also has a peak at 2x, 3x...; prefer a clear peak at half the frequency.
    half = freqs[k] / 2
    if half >= lo_hz:
        j = int(np.argmin(np.abs(freqs - half)))
        lo, hi = max(0, j - 3), j + 4
        if power[lo:hi].max() >= 0.5 * power[k]:
            k = lo + int(np.argmax(power[lo:hi]))
    return float(freqs[k]), float(power[k] / power.sum() * len(freqs) * step_hz / 0.5)


def resample(times: list[float], values: list[float], rate: float) -> list[float]:
    """Linear interpolation onto an even grid at `rate` per second."""
    if len(times) < 2:
        return []
    out, j = [], 0
    t = times[0]
    while t <= times[-1]:
        while j + 1 < len(times) - 1 and times[j + 1] < t:
            j += 1
        t0, t1 = times[j], times[j + 1]
        w = 0.0 if t1 == t0 else (t - t0) / (t1 - t0)
        out.append(values[j] + w * (values[j + 1] - values[j]))
        t += 1.0 / rate
    return out


def measure(frames: list[tuple[float, object]], t_from: float, t_to: float) -> dict:
    """Kick rate in one time window. fps = frames actually seen; rates above fps/2 can't be measured."""
    window = [f for f in frames if t_from <= f[0] <= t_to]
    if len(window) < 8:
        return {"fps": 0.0, "motion": 0.0, "kicks_hz": 0.0, "kicks_conf": 0.0}
    fps = (len(window) - 1) / (window[-1][0] - window[0][0])
    times, values = motion_signal(window)
    rate, share = dominant_rate(times, values, 0.5, fps / 2)
    # share is ~1 for a clean periodic signal (all power within one 0.5 Hz-wide peak) and small for noise.
    return {"fps": round(fps, 1), "motion": round(sum(values) / len(values), 2),
            "kicks_hz": round(rate, 2) if share >= MIN_SHARE else 0.0, "kicks_conf": round(min(1.0, share), 2)}
