/* SPDX-License-Identifier: GPL-3.0-or-later */
package dev.yt2k.sender

import java.io.EOFException
import java.io.InputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Exact Kotlin mirror of ps5/protocol/ytm_proto.h (little-endian YTM_PROTO v1).
 */
object YtmProto {
    const val MAGIC: Byte = 'Y'.code.toByte()
    const val PROTO_VER: Int = 1
    const val HEADER_SIZE: Int = 8
    const val MAX_PAYLOAD: Int = 16384
    const val TOKEN_SIZE: Int = 32
    const val SAMPLE_RATE: Int = 48000
    const val CHANNELS: Int = 2
    const val FMT_S16LE: Int = 1
    const val BYTES_PER_FRAME: Int = 4
    const val CHUNK_FRAMES: Int = 1024
    const val CHUNK_BYTES: Int = CHUNK_FRAMES * BYTES_PER_FRAME

    const val MSG_HELLO: Int = 0x01
    const val MSG_ACK: Int = 0x02
    const val MSG_PCM: Int = 0x03
    const val MSG_PING: Int = 0x04
    const val MSG_PONG: Int = 0x05
    const val MSG_STATS: Int = 0x06
    const val MSG_RESET: Int = 0x07
    const val MSG_STOP: Int = 0x08

    const val HELLO_TAKEOVER: Int = 0x0001
    const val PCM_FLAG_SILENCE: Int = 0x0001
    const val STOP_SHUTDOWN: Int = 0x0001
    const val STOP_PREEMPTED: Int = 0x0002

    const val ACK_OK: Int = 0
    const val ACK_BAD_TOKEN: Int = 1
    const val ACK_BAD_FMT: Int = 2
    const val ACK_BUSY: Int = 3
    const val ACK_BAD_VER: Int = 4

    data class Frame(val type: Int, val flags: Int, val payload: ByteArray)
    data class Ack(val version: Int, val status: Int, val workerState: Int)
    data class Stats(
        val qMs: Long,
        val wQueuedFrames: Long,
        val underruns: Long,
        val overflows: Long,
        val slipped: Long,
        val stepQ16: Long,
        val workerState: Long,
        val lastAudioRc: Long,
        val audioErrors: Long,
        val primed: Boolean,
    ) {
        val ppm: Long
            get() = (((stepQ16.toDouble() / 65536.0) - 1.0) * 1_000_000.0).toLong()
    }

    fun hexToBytes(raw: String): ByteArray? {
        val s = raw.trim()
        if (s.length != TOKEN_SIZE * 2) return null
        val out = ByteArray(TOKEN_SIZE)
        for (i in 0 until TOKEN_SIZE) {
            val hi = s[i * 2].digitToIntOrNull(16) ?: return null
            val lo = s[i * 2 + 1].digitToIntOrNull(16) ?: return null
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }

    fun buildHelloPayload(token: ByteArray): ByteArray {
        require(token.size == TOKEN_SIZE) { "token must be 32 bytes" }
        val bb = ByteBuffer.allocate(12 + TOKEN_SIZE).order(ByteOrder.LITTLE_ENDIAN)
        bb.putShort(PROTO_VER.toShort())
        bb.putShort(CHANNELS.toShort())
        bb.putInt(SAMPLE_RATE)
        bb.putInt(FMT_S16LE)
        bb.put(token)
        return bb.array()
    }

    fun packFrame(type: Int, flags: Int = 0, payload: ByteArray = ByteArray(0)): ByteArray {
        require(payload.size <= MAX_PAYLOAD) { "payload exceeds MAX_PAYLOAD" }
        val bb = ByteBuffer.allocate(HEADER_SIZE + payload.size).order(ByteOrder.LITTLE_ENDIAN)
        bb.put(MAGIC)
        bb.put(type.toByte())
        bb.putShort(flags.toShort())
        bb.putInt(payload.size)
        if (payload.isNotEmpty()) bb.put(payload)
        return bb.array()
    }

    fun packPing(tsMs: Long): ByteArray {
        val bb = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
        bb.putLong(tsMs)
        return packFrame(MSG_PING, 0, bb.array())
    }

    private fun readExact(inp: InputStream, dst: ByteArray, len: Int) {
        var off = 0
        while (off < len) {
            val n = inp.read(dst, off, len - off)
            if (n < 0) throw EOFException("remote closed connection")
            off += n
        }
    }

    fun readFrame(inp: InputStream, hdrScratch: ByteArray = ByteArray(HEADER_SIZE)): Frame {
        readExact(inp, hdrScratch, HEADER_SIZE)
        val bb = ByteBuffer.wrap(hdrScratch).order(ByteOrder.LITTLE_ENDIAN)
        val magic = bb.get()
        val type = bb.get().toInt() and 0xFF
        val flags = bb.short.toInt() and 0xFFFF
        val length = bb.int
        if (magic != MAGIC || length < 0 || length > MAX_PAYLOAD) {
            throw IllegalStateException("bad frame header magic=$magic len=$length")
        }
        val payload = ByteArray(length)
        if (length > 0) readExact(inp, payload, length)
        return Frame(type, flags, payload)
    }

    fun parseAck(payload: ByteArray): Ack {
        if (payload.size != 8) throw IllegalStateException("bad ACK len=${payload.size}")
        val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        return Ack(
            version = bb.short.toInt() and 0xFFFF,
            status = bb.short.toInt() and 0xFFFF,
            workerState = bb.int,
        )
    }

    fun parseStats(payload: ByteArray): Stats? {
        if (payload.size != 40) return null
        val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        fun u32(): Long = bb.int.toLong() and 0xFFFFFFFFL
        return Stats(
            qMs = u32(),
            wQueuedFrames = u32(),
            underruns = u32(),
            overflows = u32(),
            slipped = u32(),
            stepQ16 = u32(),
            workerState = u32(),
            lastAudioRc = u32(),
            audioErrors = u32(),
            primed = u32() != 0L,
        )
    }

    fun isAllZero(bytes: ByteArray, len: Int = bytes.size): Boolean {
        for (i in 0 until len) {
            if (bytes[i].toInt() != 0) return false
        }
        return true
    }

    /**
     * Stateful linear resampler for stereo S16LE (used only if a device rejects 48 kHz
     * and falls back to e.g. 44.1 kHz).
     */
    class StereoResampler(private val inRate: Int, private val outRate: Int = SAMPLE_RATE) {
        private val ratio = inRate.toDouble() / outRate.toDouble()
        private var phase = 0.0
        private var prevL = 0
        private var prevR = 0
        private val outBuf = ByteArray(CHUNK_BYTES)
        private var outPos = 0

        fun push(inBytes: ByteArray, byteLen: Int, onChunk: (ByteArray) -> Unit) {
            val frames = byteLen / BYTES_PER_FRAME
            if (frames <= 0) return
            if (inRate == outRate) {
                var off = 0
                while (off < frames * BYTES_PER_FRAME) {
                    val take = minOf(CHUNK_BYTES - outPos, frames * BYTES_PER_FRAME - off)
                    System.arraycopy(inBytes, off, outBuf, outPos, take)
                    outPos += take
                    off += take
                    if (outPos == CHUNK_BYTES) {
                        onChunk(outBuf.copyOf())
                        outPos = 0
                    }
                }
                return
            }

            fun sample(idx: Int, right: Boolean): Int {
                if (idx < 0) return if (right) prevR else prevL
                val o = idx * 4 + if (right) 2 else 0
                val lo = inBytes[o].toInt() and 0xFF
                val hi = inBytes[o + 1].toInt()
                return (hi shl 8) or lo
            }

            var pos = phase
            while (pos < frames) {
                val i0 = kotlin.math.floor(pos).toInt()
                val frac = pos - i0
                val i1 = if (i0 + 1 < frames) i0 + 1 else i0
                val l = (sample(i0, false) * (1.0 - frac) + sample(i1, false) * frac).toInt().coerceIn(-32768, 32767)
                val r = (sample(i0, true) * (1.0 - frac) + sample(i1, true) * frac).toInt().coerceIn(-32768, 32767)
                outBuf[outPos++] = (l and 0xFF).toByte()
                outBuf[outPos++] = ((l shr 8) and 0xFF).toByte()
                outBuf[outPos++] = (r and 0xFF).toByte()
                outBuf[outPos++] = ((r shr 8) and 0xFF).toByte()
                if (outPos == CHUNK_BYTES) {
                    onChunk(outBuf.copyOf())
                    outPos = 0
                }
                pos += ratio
            }
            phase = pos - frames
            prevL = sample(frames - 1, false)
            prevR = sample(frames - 1, true)
        }
    }
}
