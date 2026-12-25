# SPDX-License-Identifier: GPL-3.0-or-later
"""Audio downmix + resampling converter -> interleaved 48 kHz stereo S16LE PCM.

Handles real-world Windows WASAPI loopback formats (including 192 kHz 8-ch 7.1,
96 kHz, 44.1 kHz, mono/stereo/5.1/7.1, float32/int16/int32) cleanly with phase
continuity across arbitrary chunk sizes.
"""

from __future__ import annotations

import numpy as np


class AudioConverter:
    def __init__(self, in_rate: int, in_channels: int, in_format: str = "float32", out_rate: int = 48000):
        if in_rate <= 0 or in_channels <= 0 or out_rate <= 0:
            raise ValueError(f"Invalid audio parameters: rate={in_rate} ch={in_channels} out={out_rate}")
        self.in_rate = int(in_rate)
        self.in_channels = int(in_channels)
        self.in_format = in_format
        self.out_rate = int(out_rate)
        self._ratio = float(self.in_rate) / float(self.out_rate)
        self._decim = (self.in_rate // self.out_rate) if (self.in_rate % self.out_rate == 0) else 0
        self._tail = np.zeros((0, 2), dtype=np.float32)
        self._phase = 0.0

    def reset(self) -> None:
        self._tail = np.zeros((0, 2), dtype=np.float32)
        self._phase = 0.0

    def _to_float_frames(self, raw: bytes) -> np.ndarray:
        if self.in_format == "float32":
            arr = np.frombuffer(raw, dtype=np.float32)
        elif self.in_format == "int16":
            arr = np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0
        elif self.in_format == "int32":
            arr = np.frombuffer(raw, dtype=np.int32).astype(np.float32) / 2147483648.0
        else:
            raise ValueError(f"Unsupported sample format: {self.in_format}")
        frames = arr.size // self.in_channels
        if frames == 0:
            return np.zeros((0, self.in_channels), dtype=np.float32)
        return arr[: frames * self.in_channels].reshape((frames, self.in_channels))

    @staticmethod
    def _downmix_stereo(x: np.ndarray) -> np.ndarray:
        ch = x.shape[1]
        if ch == 2:
            return x.astype(np.float32, copy=False)
        if ch == 1:
            return np.repeat(x, 2, axis=1).astype(np.float32, copy=False)
        if ch == 4:  # FL FR RL RR
            left = 0.707 * x[:, 0] + 0.5 * x[:, 2]
            right = 0.707 * x[:, 1] + 0.5 * x[:, 3]
            return np.column_stack((left, right)).astype(np.float32, copy=False)
        if ch == 6:  # FL FR FC LFE BL BR (5.1)
            left = x[:, 0] + 0.707 * x[:, 2] + 0.5 * x[:, 4]
            right = x[:, 1] + 0.707 * x[:, 2] + 0.5 * x[:, 5]
            return (0.75 * np.column_stack((left, right))).astype(np.float32, copy=False)
        if ch >= 8:  # FL FR FC LFE BL BR SL SR (7.1)
            left = x[:, 0] + 0.707 * x[:, 2] + 0.5 * (x[:, 4] + x[:, 6])
            right = x[:, 1] + 0.707 * x[:, 2] + 0.5 * (x[:, 5] + x[:, 7])
            return (0.70 * np.column_stack((left, right))).astype(np.float32, copy=False)
        # Generic fallback: average even/odd pairs or first two channels.
        return x[:, :2].astype(np.float32, copy=False)

    def _resample(self, stereo: np.ndarray) -> np.ndarray:
        if self.in_rate == self.out_rate:
            return stereo
        if self._decim >= 2:
            if self._tail.shape[0]:
                stereo = np.vstack((self._tail, stereo))
            n_full = (stereo.shape[0] // self._decim) * self._decim
            self._tail = stereo[n_full:].copy()
            if n_full == 0:
                return np.zeros((0, 2), dtype=np.float32)
            # Box-filter anti-alias decimation (e.g., exact 4:1 for 192 kHz -> 48 kHz).
            return stereo[:n_full].reshape((-1, self._decim, 2)).mean(axis=1)

        # Arbitrary rate linear interpolation with persistent fractional phase.
        if self._tail.shape[0]:
            stereo = np.vstack((self._tail, stereo))
        if stereo.shape[0] < 2:
            self._tail = stereo.copy()
            return np.zeros((0, 2), dtype=np.float32)
        max_pos = float(stereo.shape[0] - 1)
        count = int(np.floor((max_pos - self._phase) / self._ratio))
        if count <= 0:
            self._tail = stereo.copy()
            return np.zeros((0, 2), dtype=np.float32)
        positions = self._phase + np.arange(count, dtype=np.float64) * self._ratio
        idx = np.floor(positions).astype(np.int64)
        frac = (positions - idx).astype(np.float32)[:, None]
        out = stereo[idx] * (1.0 - frac) + stereo[idx + 1] * frac
        next_pos = self._phase + count * self._ratio
        drop = int(np.floor(next_pos))
        self._phase = next_pos - drop
        self._tail = stereo[drop:].copy()
        return out

    def convert(self, raw: bytes) -> bytes:
        frames = self._to_float_frames(raw)
        if frames.shape[0] == 0:
            return b""
        stereo = self._downmix_stereo(frames)
        resampled = self._resample(stereo)
        if resampled.shape[0] == 0:
            return b""
        pcm = np.clip(resampled * 32767.0, -32768.0, 32767.0).astype("<i2")
        return pcm.tobytes()
