/* SPDX-License-Identifier: GPL-3.0-or-later */
package dev.yt2k.sender

import android.annotation.SuppressLint
import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.IntentCompat
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

data class StreamUiState(
    val running: Boolean = false,
    val connected: Boolean = false,
    val status: String = "Idle",
    val captureRate: Int = 0,
    val qMs: Long = 0,
    val ppm: Long = 0,
    val underruns: Long = 0,
    val overflows: Long = 0,
    val workerState: Long = 0,
    val silenceMode: Boolean = false,
    val lastError: String? = null,
)

object StreamStateHub {
    @Volatile
    var current: StreamUiState = StreamUiState()
        private set

    private val listeners = java.util.concurrent.CopyOnWriteArraySet<(StreamUiState) -> Unit>()

    fun update(next: StreamUiState) {
        current = next
        for (l in listeners) l(next)
    }

    fun addListener(l: (StreamUiState) -> Unit) {
        listeners.add(l)
        l(current)
    }

    fun removeListener(l: (StreamUiState) -> Unit) {
        listeners.remove(l)
    }
}

class StreamForegroundService : Service() {

    companion object {
        const val ACTION_START = "dev.yt2k.sender.START"
        const val ACTION_STOP = "dev.yt2k.sender.STOP"
        const val ACTION_RESET = "dev.yt2k.sender.RESET"
        const val EXTRA_RESULT_CODE = "result_code"
        const val EXTRA_PROJECTION_DATA = "projection_data"

        private const val CHANNEL_ID = "yt2k_stream_channel"
        private const val NOTIF_ID = 2048
        private const val QUEUE_CAP = 64
    }

    private data class PcmChunk(val bytes: ByteArray, val silence: Boolean)

    private val stopFlag = AtomicBoolean(false)
    private val resetPending = AtomicBoolean(false)
    private val captureHz = AtomicInteger(0)
    private val pcmQueue = ArrayBlockingQueue<PcmChunk>(QUEUE_CAP)

    @Volatile
    private var projection: MediaProjection? = null
    @Volatile
    private var wakeLock: PowerManager.WakeLock? = null
    private var captureThread: Thread? = null
    private var netThread: Thread? = null

    private val mainHandler = Handler(Looper.getMainLooper())
    private val projectionCallback = object : MediaProjection.Callback() {
        override fun onStop() {
            shutdownStream("Screen/audio capture stopped by Android", null)
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        ensureChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                shutdownStream("Stopped", null)
                return START_NOT_STICKY
            }
            ACTION_RESET -> {
                pcmQueue.clear()
                resetPending.set(true)
                return START_NOT_STICKY
            }
            ACTION_START -> {
                val cfg = Prefs.load(this)
                val tokenHex = cfg.tokenHex.trim()
                val token = if (tokenHex.isEmpty()) ByteArray(YtmProto.TOKEN_SIZE) else YtmProto.hexToBytes(tokenHex)
                if (cfg.host.isBlank() || token == null) {
                    StreamStateHub.update(StreamUiState(status = "Invalid settings", lastError = "Check PS5 host (leave token blank or enter 64 hex chars)"))
                    stopSelf()
                    return START_NOT_STICKY
                }
                val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
                val data = IntentCompat.getParcelableExtra(intent, EXTRA_PROJECTION_DATA, Intent::class.java)
                if (resultCode != Activity.RESULT_OK || data == null) {
                    StreamStateHub.update(StreamUiState(status = "Permission cancelled"))
                    stopSelf()
                    return START_NOT_STICKY
                }
                // Stop any prior session before starting a fresh one.
                teardownThreads()
                startForegroundWithType("Starting capture…")
                val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
                val mp = try {
                    mpm.getMediaProjection(resultCode, data)
                } catch (e: Exception) {
                    shutdownStream("Capture failed", e.message ?: "getMediaProjection failed")
                    return START_NOT_STICKY
                }
                if (mp == null) {
                    shutdownStream("Capture failed", "MediaProjection was null")
                    return START_NOT_STICKY
                }
                mp.registerCallback(projectionCallback, mainHandler)
                projection = mp
                startStreaming(cfg, token, mp)
            }
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        teardownThreads()
        super.onDestroy()
    }

    private fun ensureChannel() {
        val nm = getSystemService(NotificationManager::class.java)
        val ch = NotificationChannel(
            CHANNEL_ID,
            "yt2k Live Audio",
            NotificationManager.IMPORTANCE_LOW,
        ).apply {
            description = "Active internal audio stream to PS5"
            setShowBadge(false)
        }
        nm.createNotificationChannel(ch)
    }

    private fun buildNotification(text: String): Notification {
        val openPi = PendingIntent.getActivity(
            this, 0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val stopPi = PendingIntent.getService(
            this, 1,
            Intent(this, StreamForegroundService::class.java).setAction(ACTION_STOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle("yt2k streaming to PS5")
            .setContentText(text)
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setContentIntent(openPi)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .addAction(android.R.drawable.ic_media_pause, "Stop", stopPi)
            .build()
    }

    private fun startForegroundWithType(text: String) {
        val notif = buildNotification(text)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            ServiceCompat.startForeground(
                this,
                NOTIF_ID,
                notif,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION,
            )
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    private fun updateNotification(text: String) {
        val nm = getSystemService(NotificationManager::class.java)
        nm.notify(NOTIF_ID, buildNotification(text))
    }

    private fun startStreaming(cfg: AppConfig, token: ByteArray, mp: MediaProjection) {
        stopFlag.set(false)
        resetPending.set(false)
        pcmQueue.clear()

        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "yt2k:stream").apply {
            setReferenceCounted(false)
            acquire(6L * 3600L * 1000L)
        }

        StreamStateHub.update(StreamUiState(running = true, status = "Connecting to PS5…"))

        captureThread = Thread({ runCapture(mp) }, "yt2k-cap").apply {
            priority = Thread.MAX_PRIORITY - 1
            start()
        }
        netThread = Thread({ runNetwork(cfg, token) }, "yt2k-net").apply { start() }
    }

    @SuppressLint("MissingPermission")
    private fun createAudioRecord(mp: MediaProjection): Pair<AudioRecord, Int>? {
        val capCfg = AudioPlaybackCaptureConfiguration.Builder(mp)
            .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
            .build()

        for (rate in intArrayOf(48000, 44100)) {
            val minBuf = AudioRecord.getMinBufferSize(
                rate,
                AudioFormat.CHANNEL_IN_STEREO,
                AudioFormat.ENCODING_PCM_16BIT,
            )
            if (minBuf <= 0) continue
            val fmt = AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(rate)
                .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
                .build()
            val rec = try {
                AudioRecord.Builder()
                    .setAudioPlaybackCaptureConfig(capCfg)
                    .setAudioFormat(fmt)
                    .setBufferSizeInBytes(maxOf(minBuf, YtmProto.CHUNK_BYTES * 4))
                    .build()
            } catch (_: Exception) {
                continue
            }
            if (rec.state == AudioRecord.STATE_INITIALIZED) {
                return Pair(rec, rate)
            }
            rec.release()
        }
        return null
    }

    private fun runCapture(mp: MediaProjection) {
        val created = createAudioRecord(mp)
        if (created == null) {
            mainHandler.post {
                shutdownStream("AudioRecord init failed", "Device refused AudioPlaybackCapture (check RECORD_AUDIO / HyperOS screen share settings)")
            }
            return
        }
        val (rec, rate) = created
        captureHz.set(rate)
        val resampler = YtmProto.StereoResampler(rate, YtmProto.SAMPLE_RATE)
        val readBuf = ByteArray(YtmProto.CHUNK_BYTES)
        val zeroChunk = ByteArray(YtmProto.CHUNK_BYTES)
        val chunkPeriodNs = (YtmProto.CHUNK_FRAMES * 1_000_000_000L) / YtmProto.SAMPLE_RATE
        var nextDeadlineNs = System.nanoTime() + chunkPeriodNs
        var lastRealNs = System.nanoTime()

        try {
            rec.startRecording()
            while (!stopFlag.get()) {
                val n = rec.read(readBuf, 0, readBuf.size, AudioRecord.READ_NON_BLOCKING)
                val now = System.nanoTime()
                if (n > 0) {
                    val usable = n and 3.inv()
                    if (usable > 0) {
                        lastRealNs = now
                        resampler.push(readBuf, usable) { chunk ->
                            enqueueChunk(PcmChunk(chunk, YtmProto.isAllZero(chunk)))
                        }
                        nextDeadlineNs = now + chunkPeriodNs
                    }
                } else if (n < 0) {
                    mainHandler.post { shutdownStream("Capture error", "AudioRecord.read returned $n") }
                    return
                } else {
                    // Emit paced silence if app is paused or AudioFlinger stalls delivery.
                    if (now >= nextDeadlineNs) {
                        if (now - lastRealNs > 25_000_000L) {
                            enqueueChunk(PcmChunk(zeroChunk, true))
                        }
                        nextDeadlineNs += chunkPeriodNs
                        if (now - nextDeadlineNs > 200_000_000L) {
                            nextDeadlineNs = now + chunkPeriodNs
                        }
                    } else {
                        Thread.sleep(2)
                    }
                }
            }
        } catch (e: Exception) {
            if (!stopFlag.get()) {
                mainHandler.post { shutdownStream("Capture crashed", e.message ?: e.javaClass.simpleName) }
            }
        } finally {
            try { rec.stop() } catch (_: Exception) {}
            try { rec.release() } catch (_: Exception) {}
        }
    }

    private fun enqueueChunk(chunk: PcmChunk) {
        while (!pcmQueue.offer(chunk)) {
            pcmQueue.poll() // drop oldest to bound latency
        }
    }

    private fun runNetwork(cfg: AppConfig, token: ByteArray) {
        var backoffMs = 500L
        var attempt = 0
        while (!stopFlag.get()) {
            attempt++
            var sock: Socket? = null
            var rxThread: Thread? = null
            try {
                StreamStateHub.update(
                    StreamStateHub.current.copy(
                        running = true,
                        connected = false,
                        captureRate = captureHz.get(),
                        status = if (attempt == 1) "Connecting to ${cfg.host}:${cfg.streamPort}…" else "Reconnecting (#$attempt)…",
                    ),
                )
                val s = Socket()
                sock = s
                s.tcpNoDelay = true
                s.connect(InetSocketAddress(cfg.host.trim(), cfg.streamPort), 4000)
                s.soTimeout = 4000

                val out = BufferedOutputStream(s.getOutputStream(), 16384)
                val inp = BufferedInputStream(s.getInputStream(), 4096)

                val flags = if (cfg.takeover) YtmProto.HELLO_TAKEOVER else 0
                out.write(YtmProto.packFrame(YtmProto.MSG_HELLO, flags, YtmProto.buildHelloPayload(token)))
                out.flush()

                val ackFrame = YtmProto.readFrame(inp)
                if (ackFrame.type != YtmProto.MSG_ACK) {
                    throw IllegalStateException("Expected ACK, got type=${ackFrame.type}")
                }
                val ack = YtmProto.parseAck(ackFrame.payload)
                if (ack.status != YtmProto.ACK_OK) {
                    val msg = when (ack.status) {
                        YtmProto.ACK_BAD_TOKEN -> "Rejected: bad auth token"
                        YtmProto.ACK_BAD_FMT -> "Rejected: bad audio format"
                        YtmProto.ACK_BUSY -> "Busy: another sender active (enable Takeover)"
                        YtmProto.ACK_BAD_VER -> "Rejected: protocol version mismatch"
                        else -> "Rejected: ACK status=${ack.status}"
                    }
                    if (ack.status == YtmProto.ACK_BAD_TOKEN || ack.status == YtmProto.ACK_BAD_FMT || ack.status == YtmProto.ACK_BAD_VER) {
                        mainHandler.post { shutdownStream(msg, msg) }
                        return
                    }
                    throw IllegalStateException(msg)
                }

                backoffMs = 500L
                attempt = 0
                s.soTimeout = 5000
                updateNotification("Live -> ${cfg.host}:${cfg.streamPort}")
                StreamStateHub.update(
                    StreamStateHub.current.copy(
                        running = true,
                        connected = true,
                        captureRate = captureHz.get(),
                        workerState = ack.workerState.toLong(),
                        status = "Streaming live",
                        lastError = null,
                    ),
                )

                val rxStop = AtomicBoolean(false)
                rxThread = Thread({
                    val hdr = ByteArray(YtmProto.HEADER_SIZE)
                    while (!stopFlag.get() && !rxStop.get()) {
                        try {
                            val fr = YtmProto.readFrame(inp, hdr)
                            if (fr.type == YtmProto.MSG_STOP && (fr.flags and YtmProto.STOP_PREEMPTED) != 0) {
                                mainHandler.post { shutdownStream("Taken over by another device", null) }
                                break
                            }
                            if (fr.type == YtmProto.MSG_STATS) {
                                YtmProto.parseStats(fr.payload)?.let { st ->
                                    StreamStateHub.update(
                                        StreamStateHub.current.copy(
                                            qMs = st.qMs,
                                            ppm = st.ppm,
                                            underruns = st.underruns,
                                            overflows = st.overflows,
                                            workerState = st.workerState,
                                            captureRate = captureHz.get(),
                                        ),
                                    )
                                }
                            }
                        } catch (_: Exception) {
                            break
                        }
                    }
                }, "yt2k-rx").apply { start() }

                var lastPingMs = System.currentTimeMillis()
                while (!stopFlag.get()) {
                    if (resetPending.getAndSet(false)) {
                        out.write(YtmProto.packFrame(YtmProto.MSG_RESET))
                        out.flush()
                    }
                    val chunk = pcmQueue.poll(50, java.util.concurrent.TimeUnit.MILLISECONDS)
                    if (chunk != null) {
                        val pFlags = if (chunk.silence) YtmProto.PCM_FLAG_SILENCE else 0
                        out.write(YtmProto.packFrame(YtmProto.MSG_PCM, pFlags, chunk.bytes))
                        out.flush()
                        if (StreamStateHub.current.silenceMode != chunk.silence) {
                            StreamStateHub.update(StreamStateHub.current.copy(silenceMode = chunk.silence))
                        }
                    }
                    val nowMs = System.currentTimeMillis()
                    if (nowMs - lastPingMs >= 1000L) {
                        lastPingMs = nowMs
                        out.write(YtmProto.packPing(nowMs))
                        out.flush()
                    }
                }

                // Clean stop without rebooting or shutting down PS5 daemon.
                try {
                    out.write(YtmProto.packFrame(YtmProto.MSG_STOP, 0))
                    out.flush()
                } catch (_: Exception) {}
                rxStop.set(true)
            } catch (e: Exception) {
                if (!stopFlag.get()) {
                    val err = e.message ?: e.javaClass.simpleName
                    StreamStateHub.update(
                        StreamStateHub.current.copy(
                            running = true,
                            connected = false,
                            status = "Disconnected — retrying…",
                            lastError = err,
                        ),
                    )
                    updateNotification("Reconnecting…")
                    try { Thread.sleep(backoffMs) } catch (_: InterruptedException) {}
                    backoffMs = minOf(backoffMs * 2L, 2000L)
                }
            } finally {
                try { sock?.close() } catch (_: Exception) {}
                try { rxThread?.join(300) } catch (_: Exception) {}
            }
        }
    }

    private fun teardownThreads() {
        stopFlag.set(true)
        netThread?.interrupt()
        captureThread?.interrupt()
        try { netThread?.join(800) } catch (_: Exception) {}
        try { captureThread?.join(800) } catch (_: Exception) {}
        netThread = null
        captureThread = null
        pcmQueue.clear()
        val mp = projection
        projection = null
        if (mp != null) {
            try { mp.unregisterCallback(projectionCallback) } catch (_: Exception) {}
            try { mp.stop() } catch (_: Exception) {}
        }
        val wl = wakeLock
        wakeLock = null
        if (wl != null && wl.isHeld) {
            try { wl.release() } catch (_: Exception) {}
        }
    }

    private fun shutdownStream(status: String, err: String?) {
        teardownThreads()
        StreamStateHub.update(
            StreamUiState(
                running = false,
                connected = false,
                status = status,
                lastError = err,
            ),
        )
        ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
        stopSelf()
    }
}
