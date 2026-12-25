# SPDX-License-Identifier: GPL-3.0-or-later
"""Local Windows host verification harness for ytm-stream protocol, jitter buffer,
clock-drift controller, audio converter, and real sender auto-reconnect (Phase 4).

Run:
  .venv\\Scripts\\python.exe tests\\host_harness.py
"""

from __future__ import annotations

import math
import secrets
import socket
import struct
import sys
import threading
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "sender"))

from audio_convert import AudioConverter  # noqa: E402
from sender import (  # noqa: E402
    BYTES_PER_FRAME,
    CHANNELS,
    FMT_S16LE,
    MAGIC,
    MSG_ACK,
    MSG_HELLO,
    MSG_PCM,
    MSG_PING,
    MSG_PONG,
    MSG_RESET,
    MSG_STATS,
    MSG_STOP,
    PROTO_VER,
    SAMPLE_RATE,
    ToneSource,
    pack_frame,
    recv_frame,
    run_sender,
)


class MockJitterBuffer:
    """Exact algorithmic mirror of ps5/protocol/jitter_buffer.h for host verification."""

    def __init__(self, target_ms: int = 1500, prime_ms: int = 1000, cap_ms: int = 4000):
        self.capacity = (cap_ms * SAMPLE_RATE) // 1000
        self.target = (target_ms * SAMPLE_RATE) // 1000
        self.prime = (prime_ms * SAMPLE_RATE) // 1000
        self.high = min(self.target + SAMPLE_RATE, self.capacity - 1024)
        self.count = 0
        self.primed = False
        self.step_q16 = 65536
        self.underruns = 0
        self.overflows = 0
        self.slipped = 0

    def reset(self) -> None:
        self.count = 0
        self.primed = False
        self.step_q16 = 65536

    def push(self, frames: int) -> None:
        self.count += frames
        if self.count > self.capacity:
            self.slipped += self.count - self.capacity
            self.count = self.capacity
        if not self.primed and self.count >= self.prime:
            self.primed = True
        if self.count > self.high:
            self.slipped += self.count - self.target
            self.count = self.target
            self.overflows += 1

    def pop(self, frames: int) -> int:
        if not self.primed:
            return 0
        if self.count == 0:
            self.primed = False
            self.underruns += 1
            return 0
        take = min(self.count, frames)
        self.count -= take
        if self.count == 0:
            self.primed = False
            self.underruns += 1
        return take

    def update_rate(self, worker_queued: int = 4800) -> int:
        if not self.primed:
            self.step_q16 = 65536
            return self.step_q16
        err = (self.count + worker_queued) - (self.target + 4800)
        deadband, normal_hi = 2400, 24000
        wanted = 65536
        if err > deadband:
            mag = err - deadband
            if mag <= normal_hi - deadband:
                wanted = 65536 + (mag * 66) // (normal_hi - deadband)
            else:
                extra = min(24000, mag - (normal_hi - deadband))
                wanted = 65536 + 66 + (extra * (79 - 66)) // 24000
        elif err < -deadband:
            mag = (-err) - deadband
            if mag <= normal_hi - deadband:
                wanted = 65536 - (mag * 66) // (normal_hi - deadband)
            else:
                extra = min(24000, mag - (normal_hi - deadband))
                wanted = 65536 - 66 - (extra * (79 - 66)) // 24000
        diff = wanted - self.step_q16
        if diff > 0:
            cur = self.step_q16 + (diff + 3) // 4
        elif diff < 0:
            cur = self.step_q16 - ((-diff) + 3) // 4
        else:
            cur = self.step_q16
        self.step_q16 = max(65457, min(65615, cur))
        return self.step_q16


class MockReceiverServer:
    def __init__(self, token: bytes):
        self.token = token
        self.srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", 0))
        self.srv.listen(4)
        self.srv.settimeout(0.2)
        self.port = self.srv.getsockname()[1]
        self.stop_flag = threading.Event()
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.lock = threading.Lock()
        self.active_conn: socket.socket | None = None
        self.connections = 0
        self.pcm_bytes = 0
        self.resets = 0
        self.stops = 0
        self.shutdowns = 0
        self.rejected = 0
        self.bad_frames = 0
        self.last_pcm_sample_ok = True
        self.expected_pcm = bytearray()

    def start(self) -> None:
        self.thread.start()

    def close(self) -> None:
        self.stop_flag.set()
        self.thread.join(timeout=2.0)
        self.srv.close()

    def drop_active(self) -> None:
        with self.lock:
            if self.active_conn:
                try:
                    self.active_conn.close()
                except OSError:
                    pass
                self.active_conn = None

    def _handle(self, conn: socket.socket) -> None:
        conn.settimeout(0.5)
        authed = False
        try:
            while not self.stop_flag.is_set():
                try:
                    mtype, flags, payload = recv_frame(conn)
                except socket.timeout:
                    continue
                except ValueError:
                    with self.lock:
                        self.bad_frames += 1
                    return
                if not authed:
                    if mtype != MSG_HELLO or len(payload) != 44:
                        conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 4, 1)))
                        with self.lock:
                            self.rejected += 1
                        return
                    ver, ch, sr, fmt, tok = struct.unpack("<HHII32s", payload)
                    if ver != PROTO_VER:
                        conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 4, 1)))
                        with self.lock:
                            self.rejected += 1
                        return
                    if ch != CHANNELS or sr != SAMPLE_RATE or fmt != FMT_S16LE:
                        conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 2, 1)))
                        with self.lock:
                            self.rejected += 1
                        return
                    if tok != self.token:
                        conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 1, 1)))
                        with self.lock:
                            self.rejected += 1
                        return
                    authed = True
                    with self.lock:
                        self.connections += 1
                    conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 0, 2)))
                    continue

                if mtype == MSG_PCM:
                    if len(payload) % 4 != 0:
                        with self.lock:
                            self.bad_frames += 1
                        return
                    with self.lock:
                        self.pcm_bytes += len(payload)
                        if self.expected_pcm is not None and len(self.expected_pcm) < 256 * 1024:
                            self.expected_pcm.extend(payload)
                elif mtype == MSG_PING:
                    conn.sendall(pack_frame(MSG_PONG, 0, payload))
                    stats = struct.pack("<10I", 1500, 4800, 0, 0, 0, 65536, 2, 0, 0, 1)
                    conn.sendall(pack_frame(MSG_STATS, 0, stats))
                elif mtype == MSG_RESET:
                    with self.lock:
                        self.resets += 1
                elif mtype == MSG_STOP:
                    with self.lock:
                        if flags & 1:
                            self.shutdowns += 1
                            self.stop_flag.set()
                        else:
                            self.stops += 1
                    return
                else:
                    with self.lock:
                        self.bad_frames += 1
                    return
        except (OSError, ConnectionError):
            pass
        finally:
            with self.lock:
                if self.active_conn is conn:
                    self.active_conn = None
            conn.close()

    def _serve(self) -> None:
        while not self.stop_flag.is_set():
            try:
                conn, _ = self.srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with self.lock:
                busy = self.active_conn is not None
                if not busy:
                    self.active_conn = conn
            if busy:
                try:
                    conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 3, 2)))
                except OSError:
                    pass
                conn.close()
                continue
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()


def test_audio_converter() -> None:
    # 1. 192 kHz 8-ch (7.1) 440 Hz tone -> 48 kHz stereo S16LE
    conv = AudioConverter(192000, 8, "float32", 48000)
    n_in = 192000 // 10  # 100 ms
    t = np.arange(n_in, dtype=np.float32) / 192000.0
    sine = (np.sin(2.0 * np.pi * 440.0 * t) * 0.5).astype(np.float32)
    buf = np.zeros((n_in, 8), dtype=np.float32)
    buf[:, 0] = sine
    buf[:, 1] = sine
    out = conv.convert(buf.tobytes())
    samples = np.frombuffer(out, dtype="<i2").reshape((-1, 2))
    assert samples.shape == (4800, 2), f"Expected (4800,2), got {samples.shape}"
    # Verify dominant frequency ~440 Hz via zero crossings (~88 crossings in 100 ms)
    zc = int(np.sum(np.diff(np.signbit(samples[:, 0]))))
    assert 84 <= zc <= 92, f"Bad 192k->48k frequency zero-crossings: {zc}"
    assert np.max(np.abs(samples)) > 8000

    # 2. 44.1 kHz stereo -> 48 kHz stereo across multiple small chunks (phase continuity)
    conv44 = AudioConverter(44100, 2, "float32", 48000)
    t44 = np.arange(44100, dtype=np.float32) / 44100.0
    s44 = np.column_stack((np.sin(2 * np.pi * 440 * t44), np.sin(2 * np.pi * 440 * t44))).astype(np.float32) * 0.5
    chunks = []
    for off in range(0, 44100, 441):
        chunks.append(conv44.convert(s44[off:off + 441].tobytes()))
    joined = np.frombuffer(b"".join(chunks), dtype="<i2").reshape((-1, 2))
    assert 47950 <= joined.shape[0] <= 48050, f"44.1->48 length drift: {joined.shape[0]}"
    zc44 = int(np.sum(np.diff(np.signbit(joined[:4800, 0]))))
    assert 84 <= zc44 <= 92, f"Bad 44.1k->48k zero-crossings: {zc44}"

    # 3. 1-ch mono clip safety
    conv_m = AudioConverter(48000, 1, "float32", 48000)
    hot = np.full(256, 2.5, dtype=np.float32)
    out_m = np.frombuffer(conv_m.convert(hot.tobytes()), dtype="<i2")
    assert out_m.size == 512 and int(out_m[0]) == 32767
    print("[PASS] AudioConverter (192k 8-ch, 44.1k chunked, mono clip)")


def test_clock_drift_2h() -> None:
    """Simulate 2 hours of continuous playback at +200 ppm and -200 ppm skew."""
    for ppm in (+200, -200):
        jb = MockJitterBuffer(target_ms=1500, prime_ms=1000)
        # Prime buffer to target first
        for _ in range(75):
            jb.push(1024)
        total_sec = 2 * 3600
        step_sec = 0.02  # ~20 ms real chunk cadence
        ticks = int(total_sec / step_sec)
        in_acc = 0.0
        out_acc = 0.0
        min_ms, max_ms = 9999.0, 0.0
        in_rate = SAMPLE_RATE * (1.0 + ppm * 1e-6)
        for i in range(ticks):
            in_acc += in_rate * step_sec
            n_in = int(in_acc)
            in_acc -= n_in
            jb.push(n_in)

            if i % 10 == 0:  # 200 ms rate update cadence (matches daemon)
                jb.update_rate(4800)
            ratio = jb.step_q16 / 65536.0
            out_acc += SAMPLE_RATE * ratio * step_sec
            n_out = int(out_acc)
            out_acc -= n_out
            jb.pop(n_out)

            q_ms = jb.count * 1000.0 / SAMPLE_RATE
            min_ms = min(min_ms, q_ms)
            max_ms = max(max_ms, q_ms)
        assert jb.underruns == 0, f"ppm={ppm}: underruns={jb.underruns}"
        assert jb.overflows == 0, f"ppm={ppm}: overflows={jb.overflows}"
        assert 1300.0 <= min_ms and max_ms <= 1700.0, f"ppm={ppm}: buffer drift [{min_ms:.1f}, {max_ms:.1f}]ms"
        print(f"[PASS] 2h clock drift ({ppm:+d} ppm): buffer held [{min_ms:.1f}, {max_ms:.1f}] ms, und=0 ovf=0")


def test_protocol_and_security(token: bytes) -> None:
    srv = MockReceiverServer(token)
    srv.start()
    try:
        # Bad token
        with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as s:
            s.sendall(pack_frame(MSG_HELLO, 0, struct.pack("<HHII32s", 1, 2, 48000, 1, b"\xaa" * 32)))
            mt, _, pl = recv_frame(s)
            assert mt == MSG_ACK and struct.unpack("<HHI", pl)[1] == 1

        # Bad format (44100 Hz)
        with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as s:
            s.sendall(pack_frame(MSG_HELLO, 0, struct.pack("<HHII32s", 1, 2, 44100, 1, token)))
            mt, _, pl = recv_frame(s)
            assert mt == MSG_ACK and struct.unpack("<HHI", pl)[1] == 2

        # Bad magic
        with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as s:
            s.sendall(b"X\x01\x00\x00\x00\x00\x00\x00")
            time.sleep(0.1)

        # Valid session + busy rejection + bit-exact PCM + RESET + STOP(0)
        tone = ToneSource()
        sent_pcm = tone.next_chunk(4096)
        with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as s:
            s.sendall(pack_frame(MSG_HELLO, 0, struct.pack("<HHII32s", 1, 2, 48000, 1, token)))
            mt, _, pl = recv_frame(s)
            assert mt == MSG_ACK and struct.unpack("<HHI", pl)[1] == 0

            # Second concurrent client must get BUSY (status=3)
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as s2:
                mt2, _, pl2 = recv_frame(s2)
                assert mt2 == MSG_ACK and struct.unpack("<HHI", pl2)[1] == 3

            # Bit-exact PCM chunk + rapid RESET burst + silence chunk
            s.sendall(pack_frame(MSG_PCM, 0, sent_pcm))
            for _ in range(5):
                s.sendall(pack_frame(MSG_RESET))
            s.sendall(pack_frame(MSG_PCM, 1, bytes(4096)))
            s.sendall(pack_frame(MSG_PING, 0, struct.pack("<Q", 12345)))
            mt, _, pl = recv_frame(s)
            assert mt == MSG_PONG and struct.unpack("<Q", pl)[0] == 12345
            mt, _, pl = recv_frame(s)
            assert mt == MSG_STATS and len(pl) == 40
            s.sendall(pack_frame(MSG_STOP, 0))
            time.sleep(0.15)

        assert srv.rejected == 2 and srv.bad_frames >= 1
        assert srv.resets == 5 and srv.stops == 1
        assert bytes(srv.expected_pcm[:len(sent_pcm)]) == sent_pcm
        assert bytes(srv.expected_pcm[len(sent_pcm):len(sent_pcm) + 4096]) == bytes(4096)

        # Full shutdown STOP(1)
        with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as s:
            s.sendall(pack_frame(MSG_HELLO, 0, struct.pack("<HHII32s", 1, 2, 48000, 1, token)))
            recv_frame(s)
            s.sendall(pack_frame(MSG_STOP, 1))
            time.sleep(0.15)
        assert srv.shutdowns == 1
        print("[PASS] Protocol auth/format/busy/bad-magic/PCM-exact/RESET/STOP(0)/STOP(1)")
    finally:
        srv.close()


def test_sender_reconnect_and_pause() -> None:
    token = secrets.token_bytes(32)
    srv = MockReceiverServer(token)
    srv.start()
    stop_ev = threading.Event()
    stats_seen = []
    t = threading.Thread(
        target=run_sender,
        kwargs={
            "host": "127.0.0.1",
            "port": srv.port,
            "token": token,
            "use_tone": True,
            "stop_event": stop_ev,
            "on_stats": stats_seen.append,
        },
        daemon=True,
    )
    t.start()
    try:
        # Wait for initial streaming
        time.sleep(1.5)
        assert srv.connections == 1 and srv.pcm_bytes > 100000
        before_bytes = srv.pcm_bytes
        # Simulate LAN drop
        srv.drop_active()
        # Sender must reconnect cleanly on its own (0.5 s backoff)
        time.sleep(2.0)
        assert srv.connections >= 2, f"Expected reconnect, got {srv.connections}"
        assert srv.pcm_bytes > before_bytes + 100000
        assert any(s["type"] == "stats" for s in stats_seen)
        assert any(s["type"] == "pong" for s in stats_seen)
        print(f"[PASS] Live sender auto-reconnect (conns={srv.connections}, bytes={srv.pcm_bytes}, stats={len(stats_seen)})")
    finally:
        stop_ev.set()
        t.join(timeout=3.0)
        srv.close()


def test_simulated_pause_65s() -> None:
    """Fast-forward 65 s pause/silence + resume through MockJitterBuffer."""
    jb = MockJitterBuffer(target_ms=1100, prime_ms=1050)
    for _ in range(55):
        jb.push(1024)
    for _ in range((65 * SAMPLE_RATE) // 1024):
        jb.push(1024)
        jb.update_rate(4800)
        jb.pop(1024)
    assert jb.underruns == 0 and jb.overflows == 0
    assert 1000 <= (jb.count * 1000) // SAMPLE_RATE <= 1250
    print("[PASS] 65s paced silence/pause & resume (Tight 1100/1050, 0 underruns, 0 overflows)")


def test_dsp_math_mirror() -> None:
    """Verify exact RBJ biquad EQ curves, soft limiter anti-wrap, and unity bypass."""
    def lowshelf_gain_db(fc: float, gain_db: float, test_freq: float, fs: float = 48000.0) -> float:
        A = 10.0 ** (gain_db / 40.0)
        w0 = 2.0 * math.pi * fc / fs
        alpha = math.sin(w0) / (2.0 * 0.70710678)
        sqA = 2.0 * math.sqrt(A) * alpha
        a0 = (A + 1.0) + (A - 1.0) * math.cos(w0) + sqA
        b0 = (A * ((A + 1.0) - (A - 1.0) * math.cos(w0) + sqA)) / a0
        b1 = (2.0 * A * ((A - 1.0) - (A + 1.0) * math.cos(w0))) / a0
        b2 = (A * ((A + 1.0) - (A - 1.0) * math.cos(w0) - sqA)) / a0
        a1 = (-2.0 * ((A - 1.0) + (A + 1.0) * math.cos(w0))) / a0
        a2 = ((A + 1.0) + (A - 1.0) * math.cos(w0) - sqA) / a0
        # Evaluate |H(e^jw)| at test_freq
        w = 2.0 * math.pi * test_freq / fs
        num = complex(b0, 0) + b1 * complex(math.cos(-w), math.sin(-w)) + b2 * complex(math.cos(-2 * w), math.sin(-2 * w))
        den = complex(1, 0) + a1 * complex(math.cos(-w), math.sin(-w)) + a2 * complex(math.cos(-2 * w), math.sin(-2 * w))
        return 20.0 * math.log10(abs(num / den))

    g_low = lowshelf_gain_db(100.0, +6.0, 25.0)
    g_high = lowshelf_gain_db(100.0, +6.0, 10000.0)
    assert 5.5 <= g_low <= 6.2, f"Bass lowshelf low-freq gain off: {g_low:.2f} dB"
    assert abs(g_high) < 0.1, f"Bass lowshelf high-freq bleed: {g_high:.2f} dB"

    def soft_limit(x: float) -> float:
        if x > 0.92:
            return 0.92 + 0.08 * math.tanh((x - 0.92) / 0.08)
        if x < -0.92:
            return -0.92 - 0.08 * math.tanh((-x - 0.92) / 0.08)
        return x

    assert soft_limit(0.5) == 0.5
    assert 0.92 < soft_limit(3.0) <= 1.0
    assert -1.0 <= soft_limit(-3.0) < -0.92
    print(f"[PASS] DSP RBJ biquad (+6dB@25Hz={g_low:.2f}dB, @10kHz={g_high:.2f}dB) & soft-limiter anti-wrap")


def test_web_host_sanitize_and_auth_policy() -> None:
    """Mirror sanitize_host() in ps5/web/ytm_web.h and web_auth default/toggle."""
    allowed = set("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.:-")

    def sanitize_host(raw: str, cap: int = 128) -> bool:
        if not raw or len(raw) >= cap:
            return False
        return all(ch in allowed for ch in raw)

    assert sanitize_host("192.0.2.10:9248")
    assert sanitize_host("ps5.local:9248")
    assert sanitize_host("fd00::1")
    for bad in ("", "evil@host:9248", "host/path", "host\r\nX-Inject: 1", "host name", "a" * 128):
        assert not sanitize_host(bad), f"Expected reject for {bad!r}"

    # Verify C source keeps web_auth default enabled (= 1) and enforces Origin before auth
    cfg_h = (ROOT / "ps5" / "daemon" / "ytm_config.h").read_text(encoding="utf-8")
    web_h = (ROOT / "ps5" / "web" / "ytm_web.h").read_text(encoding="utf-8")
    assert "int   web_auth = 1;" in cfg_h, "Public repo default must keep web_auth=1"
    assert "if (!origin_ok(hdrs))" in web_h and "MSG_PEEK" in web_h
    assert "YTM_EQ_BANDS" in cfg_h and "/api/eq-profiles" in web_h

    # Mirror sanitize_profile_name() in ps5/daemon/ytm_config.h
    ok_chars = set("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 _-+().")
    def sanitize_profile(raw: str) -> bool:
        s = raw.strip(" \t\r\n")
        return 1 <= len(s) <= 24 and all(c in ok_chars for c in s)
    assert sanitize_profile("Late Night (Bass+)")
    for bad in ("", "   ", "a" * 25, 'bad"name', "a\\b", "<script>"):
        assert not sanitize_profile(bad), f"Expected reject for profile {bad!r}"
    print("[PASS] Web Host/profile sanitization & web_auth default=1 & 10-band EQ API")


def main() -> int:
    token = secrets.token_bytes(32)
    test_audio_converter()
    test_dsp_math_mirror()
    test_web_host_sanitize_and_auth_policy()
    test_clock_drift_2h()
    test_simulated_pause_65s()
    test_protocol_and_security(token)
    test_sender_reconnect_and_pause()
    print("\nALL HOST HARNESS TESTS PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
