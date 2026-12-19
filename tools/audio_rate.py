"""Microphone capture and pulse-rate measurement for trigger tests. Standard library only.

MicRecorder records a Windows input device through winmm (waveIn) into one buffer.
measure() reports two numbers for a stretch of sound:
- kicks: how many times a second the loudness repeats (10 ms envelope, 1-40 /s), for slow kicks;
- pitch: the strongest repetition in the raw sound (20-400 Hz), for a buzz.
Both use autocorrelation (pulse_rate).
"""
from __future__ import annotations

import array
import ctypes
import math
import sys
import time
import wave
from ctypes import wintypes
from pathlib import Path

SAMPLE_RATE = 8000  # enough for a 1 ms envelope and small files (16 KB/s)


class MicError(OSError):
    pass


class _WaveFormatEx(ctypes.Structure):
    _fields_ = [("wFormatTag", wintypes.WORD), ("nChannels", wintypes.WORD),
                ("nSamplesPerSec", wintypes.DWORD), ("nAvgBytesPerSec", wintypes.DWORD),
                ("nBlockAlign", wintypes.WORD), ("wBitsPerSample", wintypes.WORD),
                ("cbSize", wintypes.WORD)]


class _WaveHdr(ctypes.Structure):
    _fields_ = [("lpData", ctypes.c_void_p), ("dwBufferLength", wintypes.DWORD),
                ("dwBytesRecorded", wintypes.DWORD), ("dwUser", ctypes.c_size_t),
                ("dwFlags", wintypes.DWORD), ("dwLoops", wintypes.DWORD),
                ("lpNext", ctypes.c_void_p), ("reserved", ctypes.c_size_t)]


class _WaveInCaps(ctypes.Structure):
    _fields_ = [("wMid", wintypes.WORD), ("wPid", wintypes.WORD), ("vDriverVersion", wintypes.UINT),
                ("szPname", wintypes.WCHAR * 32), ("dwFormats", wintypes.DWORD),
                ("wChannels", wintypes.WORD), ("wReserved1", wintypes.WORD)]


WAVE_MAPPER = 0xFFFFFFFF  # Windows' default input
VIRTUAL_HINTS = ("voicemeeter", "vb-audio", "virtual", "stereo mix", "cable output")
PREFERRED_HINTS = ("droidcam",)  # a phone microphone through DroidCam beats any built-in one


def list_input_devices() -> list[tuple[int, str]]:
    """[(index, name)] of the waveIn devices (names are cut to 31 characters by winmm)."""
    if sys.platform != "win32":
        return []
    winmm = ctypes.WinDLL("winmm")
    out = []
    for i in range(winmm.waveInGetNumDevs()):
        caps = _WaveInCaps()
        if winmm.waveInGetDevCapsW(i, ctypes.byref(caps), ctypes.sizeof(caps)) == 0:
            out.append((i, caps.szPname))
    return out


def pick_device(spec: str, devices: list[tuple[int, str]]) -> tuple[int, str]:
    """'auto': a DroidCam microphone if there is one, else the first device that is not a virtual channel
    (Voicemeeter etc.), else the default.
    'default': Windows' default. A number: that index. Anything else: the first name containing it."""
    spec = spec.strip()
    if spec == "default":
        return WAVE_MAPPER, "Windows default input"
    if spec == "auto":
        preferred = [d for d in devices if any(h in d[1].lower() for h in PREFERRED_HINTS)]
        if preferred:
            return preferred[0]
        real = [d for d in devices if not any(h in d[1].lower() for h in VIRTUAL_HINTS)]
        return real[0] if real else (WAVE_MAPPER, "Windows default input")
    if spec.isdigit():
        for d in devices:
            if d[0] == int(spec):
                return d
        raise MicError(f"no input device {spec}; devices: {devices}")
    for d in devices:
        if spec.lower() in d[1].lower():
            return d
    raise MicError(f"no input device named like {spec!r}; devices: {devices}")


class MicRecorder:
    """Records mono 16-bit audio from one input device (default: Windows' default) until stop()."""

    def __init__(self, max_seconds: float, rate: int = SAMPLE_RATE, device: int = WAVE_MAPPER):
        if sys.platform != "win32":
            raise MicError("microphone capture is only implemented for Windows")
        self.rate = rate
        self.device = device
        self._winmm = ctypes.WinDLL("winmm")
        self._handle = wintypes.HANDLE()
        self._buffer = ctypes.create_string_buffer(int(max_seconds * rate) * 2)
        self._header = _WaveHdr()
        self.started_at: float | None = None

    def _check(self, result: int, what: str) -> None:
        if result != 0:
            raise MicError(f"{what} failed (MMRESULT {result}). Is a microphone connected, and may "
                           "desktop apps use it (Settings > Privacy > Microphone)?")

    def start(self) -> None:
        fmt = _WaveFormatEx(1, 1, self.rate, self.rate * 2, 2, 16, 0)
        self._check(self._winmm.waveInOpen(ctypes.byref(self._handle), wintypes.UINT(self.device),
                                           ctypes.byref(fmt), None, None, 0), "waveInOpen")
        self._header.lpData = ctypes.cast(self._buffer, ctypes.c_void_p)
        self._header.dwBufferLength = len(self._buffer)
        size = ctypes.sizeof(_WaveHdr)
        self._check(self._winmm.waveInPrepareHeader(self._handle, ctypes.byref(self._header), size),
                    "waveInPrepareHeader")
        self._check(self._winmm.waveInAddBuffer(self._handle, ctypes.byref(self._header), size),
                    "waveInAddBuffer")
        self._check(self._winmm.waveInStart(self._handle), "waveInStart")
        self.started_at = time.perf_counter()

    def stop(self) -> array.array:
        self._winmm.waveInStop(self._handle)
        self._winmm.waveInReset(self._handle)
        self._winmm.waveInUnprepareHeader(self._handle, ctypes.byref(self._header), ctypes.sizeof(_WaveHdr))
        self._winmm.waveInClose(self._handle)
        samples = array.array("h")
        samples.frombytes(self._buffer.raw[: self._header.dwBytesRecorded])
        return samples


def write_wav(path: Path, samples: array.array, rate: int) -> None:
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(samples.tobytes())


def envelope(samples, rate: int, block_ms: float = 1.0) -> list[float]:
    """Mean absolute amplitude per block, after removing the DC offset."""
    if not samples:
        return []
    mean = sum(samples) / len(samples)
    n = max(1, int(rate * block_ms / 1000))
    return [sum(abs(s - mean) for s in samples[i:i + n]) / n for i in range(0, len(samples) - n + 1, n)]


def level_db(samples) -> float:
    if not samples:
        return -120.0
    mean = sum(samples) / len(samples)
    rms = math.sqrt(sum((s - mean) ** 2 for s in samples) / len(samples))
    return 20 * math.log10(max(rms, 1e-3) / 32768)


def pulse_rate(env: list[float], env_rate: float, min_hz: float = 2.0, max_hz: float = 200.0) -> tuple[float, float]:
    """(repetitions per second, confidence 0..1) of the loudness envelope. (0, 0) if flat or too short.

    Confidence is the normalised autocorrelation at the chosen lag. Among lags whose correlation is
    at least 85 % of the best one, the shortest wins, so a 10 Hz train is not read as 5 Hz.
    """
    n = len(env)
    lo = max(1, int(env_rate / max_hz))
    hi = min(n // 2, int(env_rate / min_hz))
    if hi <= lo:
        return 0.0, 0.0
    mean = sum(env) / n
    x = [v - mean for v in env]
    energy = sum(v * v for v in x)
    if energy <= 0:
        return 0.0, 0.0
    corr = {}
    for lag in range(lo, hi + 1):
        c = sum(x[i] * x[i + lag] for i in range(n - lag))
        corr[lag] = c / energy * n / (n - lag)
    # only local maxima count as candidate periods
    peaks = [lag for lag in range(lo + 1, hi) if corr[lag] >= corr[lag - 1] and corr[lag] >= corr[lag + 1]]
    if not peaks:
        return 0.0, 0.0
    best = max(corr[lag] for lag in peaks)
    if best <= 0:
        return 0.0, 0.0
    lag = min(lag for lag in peaks if corr[lag] >= 0.85 * best)
    # refine with a parabola through the neighbours
    a, b, c = corr[lag - 1], corr[lag], corr[lag + 1]
    denom = a - 2 * b + c
    shift = 0.5 * (a - c) / denom if denom else 0.0
    return env_rate / (lag + shift), max(0.0, min(1.0, b))


ENVELOPE_MS = 10.0
MIN_KICK_DEPTH = 0.25
MIN_LEVEL_DB = -80.0


def measure(samples, rate: int = SAMPLE_RATE) -> dict:
    """{'level_db', 'depth', 'kicks_hz', 'kicks_conf', 'pitch_hz', 'pitch_conf'} for one stretch of audio.

    depth = how much the loudness swings (std / mean of the 10 ms envelope).
    """
    env = envelope(samples, rate, ENVELOPE_MS)
    depth = 0.0
    if env and sum(env) > 0:
        m = sum(env) / len(env)
        depth = math.sqrt(sum((v - m) ** 2 for v in env) / len(env)) / m
    # A steady buzz still ripples a little in a 10 ms envelope (depth <= 0.11 for tones >= 40 Hz);
    # kicks switch the sound on and off (depth >= 0.8). Below MIN_KICK_DEPTH there are no kicks.
    loud = level_db(samples) > MIN_LEVEL_DB  # below this it is the recorder's own noise floor
    kicks, kconf = (pulse_rate(env, 1000.0 / ENVELOPE_MS, 1.0, 40.0)
                    if depth >= MIN_KICK_DEPTH and loud else (0.0, 0.0))
    mid = len(samples) // 2
    chunk = list(samples[max(0, mid - rate // 4): mid + rate // 4])  # 0.5 s from the middle
    if chunk:
        m = sum(chunk) / len(chunk)
        chunk = [v - m for v in chunk]
    pitch, pconf = pulse_rate(chunk, float(rate), 20.0, 400.0) if loud else (0.0, 0.0)
    return {"level_db": round(level_db(samples), 1), "depth": round(depth, 2), "kicks_hz": round(kicks, 2), "kicks_conf": round(kconf, 2),
            "pitch_hz": round(pitch, 1), "pitch_conf": round(pconf, 2)}


def spectrum_rates(samples, rate: int = SAMPLE_RATE) -> dict:
    """Needs numpy. {'pulse_hz', 'pulse_share', 'tone_hz', 'tone_share'} from Fourier spectra.

    pulse: the strongest repetition of the loudness (|x| smoothed over 2 ms) between 1.5 and 150 Hz,
    moved down to half its frequency when that is nearly as strong (a kick train has harmonics).
    tone: the strongest frequency of the sound itself between 20 and 200 Hz (a buzz).
    share: that peak's part of the band's power, in %. On the KP70C sweep of 2026-12-19 real
    rates scored 0.7-1.7 % against 0.1-0.3 % for noise.
    """
    import numpy as np  # noqa: PLC0415
    x = np.asarray(samples, dtype=float)
    if len(x) < rate // 2 or level_db(samples) <= MIN_LEVEL_DB:
        return {"pulse_hz": 0.0, "pulse_share": 0.0, "tone_hz": 0.0, "tone_share": 0.0}
    x = x - x.mean()
    k = max(1, int(rate * 0.002))
    env = np.convolve(np.abs(x), np.ones(k) / k, mode="same")[:: max(1, rate // 1000)]
    env = env - env.mean()
    env_rate = rate / max(1, rate // 1000)

    def peak(signal, srate, lo, hi):
        n = 1 << 16 if len(signal) < (1 << 16) else 1 << (int(np.log2(len(signal))) + 1)
        power = np.abs(np.fft.rfft(signal * np.hanning(len(signal)), n)) ** 2
        freqs = np.fft.rfftfreq(n, 1 / srate)
        band = (freqs >= lo) & (freqs <= hi)
        f, p = freqs[band], power[band]
        i = int(np.argmax(p))
        half = f[i] / 2
        if half >= lo:
            j = (f >= half * 0.95) & (f <= half * 1.05)
            if j.any() and p[j].max() >= 0.5 * p[i]:
                i = int(np.flatnonzero(j)[np.argmax(p[j])])
        return float(f[i]), float(p[i] / p.sum() * 100)

    pulse, pshare = peak(env, env_rate, 1.5, 150.0)
    tone, tshare = peak(x, rate, 20.0, 200.0)
    return {"pulse_hz": round(pulse, 1), "pulse_share": round(pshare, 2),
            "tone_hz": round(tone, 1), "tone_share": round(tshare, 2)}
