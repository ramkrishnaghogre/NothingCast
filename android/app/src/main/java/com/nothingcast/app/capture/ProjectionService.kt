package com.nothingcast.app.capture

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.app.Notification
import android.app.PendingIntent
import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import android.util.DisplayMetrics
import android.util.Log
import android.view.Surface
import android.view.WindowManager
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import com.nothingcast.app.NothingCastApp
import com.nothingcast.app.R
import com.nothingcast.app.net.CastSession
import com.nothingcast.app.net.Protocol
import com.nothingcast.app.net.TrustStore
import com.nothingcast.app.ui.AudioCodecOption
import com.nothingcast.app.ui.CastSettings
import com.nothingcast.app.ui.CastState
import com.nothingcast.app.ui.MainActivity
import com.nothingcast.app.ui.ProjectionStatus
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * Android 14-17 compliant Foreground Service handling:
 * - E2E-encrypted session setup (ECDH P-256 + AES-256-GCM)
 * - Hardware H.264 MediaCodec screen encoding via VirtualDisplay
 * - AudioPlaybackCapture (Opus 48kHz stereo or PCM16 lossless fallback)
 * - Dynamic orientation/resize handling
 * - Zero AccessibilityService, zero USB, zero Developer Options
 */
class ProjectionService : Service() {

    private var wakeLock: PowerManager.WakeLock? = null
    private var mediaProjection: MediaProjection? = null
    private var virtualDisplay: VirtualDisplay? = null
    private var videoEncoder: MediaCodec? = null
    private var inputSurface: Surface? = null
    private var audioRecord: AudioRecord? = null
    private var audioEncoder: MediaCodec? = null
    private var session: CastSession? = null

    private val running = AtomicBoolean(false)
    private val keyframeNeeded = AtomicBoolean(false)
    private val framesSentInWindow = AtomicInteger(0)

    private var videoThread: Thread? = null
    private var audioThread: Thread? = null
    private var statsThread: Thread? = null
    private var workThread: Thread? = null

    @Volatile private var cachedSpsPps: ByteArray? = null
    @Volatile private var streamWidth = 0
    @Volatile private var streamHeight = 0
    @Volatile private var streamFps = 60
    @Volatile private var audioActive = false
    @Volatile private var activeAudioCodec = "off"
    @Volatile private var targetName = "Windows PC"
    @Volatile private var targetHost = ""
    @Volatile private var targetFingerprintShort = ""

    private val mainHandler = Handler(Looper.getMainLooper())
    private var unlockReceiverRegistered = false
    @Volatile private var lastHostId = ""
    @Volatile private var lastPort = Protocol.DEFAULT_TCP_PORT

    private val unlockReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action == Intent.ACTION_USER_PRESENT && running.get()) {
                Log.i(TAG, "Phone unlocked — refreshing stream / requesting keyframe")
                val s = session
                if (s == null || s.isClosed()) {
                    // Attempt seamless socket reconnect using the still-valid MediaProjection token
                    reconnectSessionOnUnlock()
                } else {
                    requestKeyframe()
                    Thread({ runCatching { s.sendPing() } }, "NC-UnlockPing").apply {
                        isDaemon = true; start()
                    }
                }
            }
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopProjection("Stopped")
            return START_NOT_STICKY
        }

        val resultCode = intent?.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
            ?: Activity.RESULT_CANCELED
        val data: Intent? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent?.getParcelableExtra(EXTRA_PROJECTION_DATA, Intent::class.java)
        } else {
            @Suppress("DEPRECATION")
            intent?.getParcelableExtra(EXTRA_PROJECTION_DATA)
        }
        val host = intent?.getStringExtra(EXTRA_HOST) ?: return START_NOT_STICKY
        val tcpPort = intent.getIntExtra(EXTRA_PORT, Protocol.DEFAULT_TCP_PORT)
        val name = intent.getStringExtra(EXTRA_NAME) ?: host
        val hostId = intent.getStringExtra(EXTRA_HOST_ID) ?: ""
        val pin = intent.getStringExtra(EXTRA_PIN)

        if (resultCode != Activity.RESULT_OK || data == null) {
            CastState.update(ProjectionStatus.Error("Screen capture permission was not granted"))
            stopSelf()
            return START_NOT_STICKY
        }

        // Stop any previous session cleanly
        stopInternal()

        targetName = name
        targetHost = host
        lastHostId = hostId
        lastPort = tcpPort
        CastState.update(ProjectionStatus.Connecting(name))
        registerUnlockReceiver()

        // Android 14-17 strictly requires startForeground(MEDIA_PROJECTION) BEFORE getMediaProjection()
        getSystemService(android.app.NotificationManager::class.java).cancel(QUICK_START_NOTIF_ID)
        startForeground(
            NOTIFICATION_ID,
            buildNotification("Connecting to $name…"),
            ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
        )

        val pm = getSystemService(PowerManager::class.java)
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "NothingCast::Stream").apply {
            setReferenceCounted(false)
            runCatching { acquire(6 * 60 * 60 * 1000L) }
        }

        running.set(true)
        val settings = CastSettings.load(this)

        workThread = Thread({
            try {
                // 1. E2E-encrypted handshake
                val castSession = CastSession(
                    host = host,
                    tcpPort = tcpPort,
                    trustStore = TrustStore(this),
                    onKeyframeRequested = { requestKeyframe() },
                    onRemoteStop = { mainHandler.post { stopProjection(null) } }
                )
                session = castSession
                val conn = castSession.connectAndAuthenticate(name, hostId, pin)
                if (conn !is CastSession.ConnectResult.Ready) {
                    val fail = conn as CastSession.ConnectResult.Failed
                    CastState.update(ProjectionStatus.Error(fail.reason, fail.needsPairing))
                    mainHandler.post { stopSelfInternal() }
                    return@Thread
                }
                if (!running.get()) {
                    castSession.close()
                    return@Thread
                }

                targetFingerprintShort = conn.laptop.shortFingerprint

                // 2. Obtain MediaProjection token (strictly after startForeground)
                val mpm = getSystemService(MediaProjectionManager::class.java)
                val projection = mpm.getMediaProjection(resultCode, data)
                if (projection == null) {
                    CastState.update(ProjectionStatus.Error("Unable to start MediaProjection"))
                    mainHandler.post { stopSelfInternal() }
                    return@Thread
                }
                mediaProjection = projection
                projection.registerCallback(projectionCallback, mainHandler)

                // 3. Determine optimal even encoder size
                val (w, h, dpi) = computeCaptureSize(settings.resolution.maxLongEdge)
                streamWidth = w
                streamHeight = h
                streamFps = settings.fps

                // 4. Start hardware H.264 encoder + VirtualDisplay
                startVideoPipeline(projection, w, h, dpi, settings.fps, settings.bitrateMbps * 1000)

                // 5. Start AudioPlaybackCapture (Opus or PCM16) if enabled & permitted
                val canAudio = settings.includeAudio &&
                    ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) ==
                    PackageManager.PERMISSION_GRANTED
                if (canAudio) {
                    val startedCodec = startAudioPipeline(projection, settings.audioCodec)
                    audioActive = startedCodec != "off"
                    activeAudioCodec = startedCodec
                } else {
                    audioActive = false
                    activeAudioCodec = "off"
                }

                // 6. Tell PC to open/prepare decoders & synchronized A/V buffer
                castSession.sendStartStream(
                    width = w,
                    height = h,
                    fps = settings.fps,
                    videoCodec = "h264",
                    audioCodec = if (audioActive) activeAudioCodec else "off",
                    audioRate = SAMPLE_RATE,
                    audioChannels = CHANNELS,
                    bitrateKbps = settings.bitrateMbps * 1000,
                    bufferMs = settings.bufferMs
                )

                // Update notification & UI
                updateNotification("Casting securely to $name • ${w}×${h}")
                CastState.update(
                    ProjectionStatus.Casting(
                        targetName = name,
                        targetHost = host,
                        fingerprintShort = targetFingerprintShort,
                        width = w,
                        height = h,
                        fps = 0,
                        bitrateKbps = 0,
                        rttMs = castSession.rttMs,
                        audioActive = audioActive,
                        audioCodec = activeAudioCodec
                    )
                )

                startStatsLoop()
            } catch (e: Exception) {
                Log.e(TAG, "Projection startup error", e)
                CastState.update(ProjectionStatus.Error(e.message ?: "Failed to start projection"))
                mainHandler.post { stopSelfInternal() }
            }
        }, "NC-Bootstrap").apply { start() }

        return START_NOT_STICKY
    }

    private val projectionCallback = object : MediaProjection.Callback() {
        override fun onStop() {
            Log.i(TAG, "MediaProjection stopped by system")
            stopProjection(null)
        }

        override fun onCapturedContentResize(width: Int, height: Int) {
            if (!running.get() || width <= 0 || height <= 0) return
            val settings = CastSettings.load(this@ProjectionService)
            val maxEdge = settings.resolution.maxLongEdge
            val scale = minOf(1.0, maxEdge.toDouble() / maxOf(width, height).toDouble())
            val newW = makeEven((width * scale).toInt()).coerceAtLeast(320)
            val newH = makeEven((height * scale).toInt()).coerceAtLeast(320)
            if (newW == streamWidth && newH == streamHeight) return
            Log.i(TAG, "Captured content resized: ${newW}x${newH}")
            reconfigureVideoSize(newW, newH, settings.fps, settings.bitrateMbps * 1000)
        }
    }

    private fun computeCaptureSize(maxLongEdge: Int): Triple<Int, Int, Int> {
        val wm = getSystemService(WindowManager::class.java)
        val bounds = wm.maximumWindowMetrics.bounds
        val realW = bounds.width().coerceAtLeast(720)
        val realH = bounds.height().coerceAtLeast(1280)
        val dpi = resources.configuration.densityDpi
        val scale = minOf(1.0, maxLongEdge.toDouble() / maxOf(realW, realH).toDouble())
        val w = makeEven((realW * scale).toInt())
        val h = makeEven((realH * scale).toInt())
        return Triple(w, h, dpi)
    }

    private fun makeEven(v: Int): Int = (v and 1.inv()).coerceAtLeast(2)

    private fun startVideoPipeline(
        projection: MediaProjection,
        width: Int,
        height: Int,
        dpi: Int,
        fps: Int,
        bitrateKbps: Int
    ) {
        val fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, bitrateKbps * 1000)
            setInteger(MediaFormat.KEY_FRAME_RATE, fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
            // High-quality H.264 High Profile (CABAC + 8x8 transform) with CBR so peaks never saturate 2.4 GHz Wi-Fi
            setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
            setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileHigh)
            setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel42)
            setInteger(MediaFormat.KEY_PRIORITY, 0)
            setInteger(MediaFormat.KEY_OPERATING_RATE, fps)
            setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 33_333) // smooth pacing on static frames
            setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709)
            setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
            runCatching { setInteger(MediaFormat.KEY_PREPEND_HEADER_TO_SYNC_FRAMES, 1) }
        }

        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        try {
            codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        } catch (e: Exception) {
            Log.w(TAG, "Falling back from High Profile: ${e.message}")
            val fallbackFmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, bitrateKbps * 1000)
                setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
                setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 33_333)
            }
            codec.configure(fallbackFmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        }

        val surface = codec.createInputSurface()
        inputSurface = surface
        videoEncoder = codec
        codec.start()

        virtualDisplay = projection.createVirtualDisplay(
            "NothingCast",
            width,
            height,
            dpi,
            DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
            surface,
            null,
            mainHandler
        )

        videoThread = Thread({ drainVideoLoop(codec) }, "NC-VideoEnc").apply {
            priority = Thread.MAX_PRIORITY - 1
            start()
        }
    }

    private fun reconfigureVideoSize(newW: Int, newH: Int, fps: Int, bitrateKbps: Int) {
        val vd = virtualDisplay ?: return
        // Android 14-17 forbids calling createVirtualDisplay() twice on the same MediaProjection!
        // Instead, detach surface, recreate MediaCodec at the new size, resize() & setSurface().
        runCatching { vd.setSurface(null) }

        val oldCodec = videoEncoder
        val oldSurface = inputSurface
        videoEncoder = null
        inputSurface = null
        cachedSpsPps = null
        runCatching { oldCodec?.stop() }
        runCatching { oldCodec?.release() }
        runCatching { oldSurface?.release() }

        streamWidth = newW
        streamHeight = newH
        val dpi = resources.configuration.densityDpi

        val codec = createAndStartVideoEncoder(newW, newH, fps, bitrateKbps) ?: return
        val surface = codec.createInputSurface()
        inputSurface = surface
        videoEncoder = codec
        codec.start()

        runCatching { vd.resize(newW, newH, dpi) }
        runCatching { vd.setSurface(surface) }

        videoThread = Thread({ drainVideoLoop(codec) }, "NC-VideoEnc").apply {
            priority = Thread.MAX_PRIORITY - 1
            start()
        }

        // Note: receiver's H.264 decoder detects the new SPS/PPS dimensions seamlessly
        // via MF_E_TRANSFORM_STREAM_CHANGE — no need to restart audio or re-pre-roll!
        val settings = CastSettings.load(this)
        Thread({
            runCatching {
                session?.sendPing()
            }
        }, "NC-ResizePing").apply { isDaemon = true; start() }
        updateNotification("Casting securely to $targetName • ${newW}×${newH}")
        Log.i(TAG, "Video seamlessly resized to ${newW}x${newH} (buf=${settings.bufferMs}ms)")
    }

    private fun createAndStartVideoEncoder(width: Int, height: Int, fps: Int, bitrateKbps: Int): MediaCodec? {
        return try {
            val fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, bitrateKbps * 1000)
                setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
                setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
                setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileHigh)
                setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel42)
                setInteger(MediaFormat.KEY_PRIORITY, 0)
                setInteger(MediaFormat.KEY_OPERATING_RATE, fps)
                setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 33_333)
                setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709)
                setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
                runCatching { setInteger(MediaFormat.KEY_PREPEND_HEADER_TO_SYNC_FRAMES, 1) }
            }
            val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
            try {
                codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            } catch (e: Exception) {
                Log.w(TAG, "Fallback encoder config on resize: ${e.message}")
                val fb = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
                    setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                    setInteger(MediaFormat.KEY_BIT_RATE, bitrateKbps * 1000)
                    setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                    setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
                    setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 33_333)
                }
                codec.configure(fb, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            }
            codec
        } catch (e: Exception) {
            Log.e(TAG, "Failed to recreate encoder: ${e.message}")
            null
        }
    }

    private fun requestKeyframe() {
        keyframeNeeded.set(true)
        val enc = videoEncoder ?: return
        val b = Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) }
        runCatching { enc.setParameters(b) }
    }

    private fun drainVideoLoop(codec: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        var scratch = ByteArray(256 * 1024)
        while (running.get() && videoEncoder === codec) {
            if (keyframeNeeded.getAndSet(false)) {
                val b = Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) }
                runCatching { codec.setParameters(b) }
            }
            val outIdx = try {
                codec.dequeueOutputBuffer(info, 15_000)
            } catch (_: Exception) {
                break
            }
            if (outIdx < 0) continue

            try {
                val buf = codec.getOutputBuffer(outIdx) ?: continue
                if (info.size > 0) {
                    buf.position(info.offset)
                    buf.limit(info.offset + info.size)
                    val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                    val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0

                    if (isConfig) {
                        val cfg = ByteArray(info.size)
                        buf.get(cfg)
                        cachedSpsPps = cfg
                        session?.sendMediaFrame(
                            Protocol.STREAM_VIDEO_H264,
                            Protocol.FLAG_CONFIG,
                            SystemClock.elapsedRealtimeNanos() / 1000L,
                            cfg, 0, cfg.size
                        )
                    } else {
                        val sps = cachedSpsPps
                        val ptsUs = SystemClock.elapsedRealtimeNanos() / 1000L
                        val needLen = info.size + if (isKey && sps != null) sps.size else 0
                        if (scratch.size < needLen) scratch = ByteArray(needLen + 65536)

                        if (isKey && sps != null) {
                            // Ensure every IDR frame is self-contained even if receiver missed earlier packets
                            System.arraycopy(sps, 0, scratch, 0, sps.size)
                            buf.get(scratch, sps.size, info.size)
                            val sendBytes = if (startsWithSps(scratch, sps.size, info.size)) {
                                // Encoder already prepended SPS/PPS
                                System.arraycopy(scratch, sps.size, scratch, 0, info.size)
                                info.size
                            } else needLen
                            session?.sendMediaFrame(
                                Protocol.STREAM_VIDEO_H264,
                                Protocol.FLAG_KEYFRAME,
                                ptsUs,
                                scratch, 0, sendBytes
                            )
                        } else {
                            buf.get(scratch, 0, info.size)
                            val flags: Byte = if (isKey) Protocol.FLAG_KEYFRAME else 0
                            session?.sendMediaFrame(
                                Protocol.STREAM_VIDEO_H264,
                                flags,
                                ptsUs,
                                scratch, 0, info.size
                            )
                        }
                        framesSentInWindow.incrementAndGet()
                    }
                }
            } finally {
                runCatching { codec.releaseOutputBuffer(outIdx, false) }
            }
        }
    }

    private fun startsWithSps(buf: ByteArray, off: Int, len: Int): Boolean {
        if (len < 5) return false
        val p = off
        return if (buf[p] == 0.toByte() && buf[p + 1] == 0.toByte() && buf[p + 2] == 0.toByte() && buf[p + 3] == 1.toByte()) {
            (buf[p + 4].toInt() and 0x1F) == 7
        } else if (buf[p] == 0.toByte() && buf[p + 1] == 0.toByte() && buf[p + 2] == 1.toByte()) {
            (buf[p + 3].toInt() and 0x1F) == 7
        } else false
    }

    @SuppressLint("MissingPermission")
    private fun startAudioPipeline(projection: MediaProjection, pref: AudioCodecOption): String {
        return try {
            val captureCfg = AudioPlaybackCaptureConfiguration.Builder(projection)
                .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                .addMatchingUsage(AudioAttributes.USAGE_GAME)
                .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
                .build()

            val audioFmt = AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(SAMPLE_RATE)
                .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
                .build()

            val minBuf = AudioRecord.getMinBufferSize(
                SAMPLE_RATE, AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT
            )
            // 20 ms frame = 960 samples * 2 ch * 2 bytes = 3840 bytes
            val frameBytes = 3840
            val recBuf = maxOf(minBuf * 2, frameBytes * 4)

            val record = AudioRecord.Builder()
                .setAudioFormat(audioFmt)
                .setBufferSizeInBytes(recBuf)
                .setAudioPlaybackCaptureConfig(captureCfg)
                .build()

            if (record.state != AudioRecord.STATE_INITIALIZED) {
                record.release()
                return "off"
            }
            audioRecord = record
            record.startRecording()

            if (pref == AudioCodecOption.OPUS) {
                val enc = tryCreateOpusEncoder()
                if (enc != null) {
                    audioEncoder = enc
                    audioThread = Thread({ runOpusAudioLoop(record, enc, frameBytes) }, "NC-AudioOpus").apply {
                        priority = Thread.MAX_PRIORITY - 1
                        start()
                    }
                    return "opus"
                }
            }

            // Lossless PCM 16-bit LE 48kHz stereo fallback (10ms chunks = 1920 bytes, ~1.5 Mbps, ultra-low latency!)
            audioThread = Thread({ runPcmAudioLoop(record) }, "NC-AudioPCM").apply {
                priority = Thread.MAX_PRIORITY - 1
                start()
            }
            "pcm"
        } catch (e: Exception) {
            Log.w(TAG, "Audio capture unavailable: ${e.message}")
            "off"
        }
    }

    private fun tryCreateOpusEncoder(): MediaCodec? {
        return try {
            val fmt = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, SAMPLE_RATE, CHANNELS).apply {
                setInteger(MediaFormat.KEY_BIT_RATE, 128_000)
                setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 8192)
            }
            val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS)
            codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            codec.start()
            codec
        } catch (e: Exception) {
            Log.w(TAG, "Opus encoder init failed, falling back to PCM: ${e.message}")
            null
        }
    }

    private fun runOpusAudioLoop(record: AudioRecord, enc: MediaCodec, frameBytes: Int) {
        val pcmBuf = ByteArray(frameBytes)
        val info = MediaCodec.BufferInfo()
        val pktBuf = ByteArray(4096)
        while (running.get()) {
            val read = record.read(pcmBuf, 0, frameBytes, AudioRecord.READ_BLOCKING)
            if (read <= 0) continue
            val ptsUs = SystemClock.elapsedRealtimeNanos() / 1000L
            val inIdx = try { enc.dequeueInputBuffer(10_000) } catch (_: Exception) { break }
            if (inIdx >= 0) {
                val inBuf = enc.getInputBuffer(inIdx) ?: continue
                inBuf.clear()
                inBuf.put(pcmBuf, 0, read)
                runCatching { enc.queueInputBuffer(inIdx, 0, read, ptsUs, 0) }
            }
            while (running.get()) {
                val outIdx = try { enc.dequeueOutputBuffer(info, 0) } catch (_: Exception) { return }
                if (outIdx < 0) break
                try {
                    val outBuf = enc.getOutputBuffer(outIdx) ?: continue
                    val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                    if (info.size > 0 && !isConfig) {
                        val copy = minOf(info.size, pktBuf.size)
                        outBuf.position(info.offset)
                        outBuf.get(pktBuf, 0, copy)
                        session?.sendMediaFrame(
                            Protocol.STREAM_AUDIO_OPUS,
                            0,
                            info.presentationTimeUs,
                            pktBuf, 0, copy
                        )
                    }
                } finally {
                    runCatching { enc.releaseOutputBuffer(outIdx, false) }
                }
            }
        }
    }

    private fun runPcmAudioLoop(record: AudioRecord) {
        // 20 ms chunks = 960 samples * 2 ch * 2 bytes = 3840 bytes (efficient over TCP, clean timing!)
        val chunk = ByteArray(3840)
        while (running.get()) {
            val read = record.read(chunk, 0, chunk.size, AudioRecord.READ_BLOCKING)
            if (read <= 0) continue
            val ptsUs = SystemClock.elapsedRealtimeNanos() / 1000L
            session?.sendMediaFrame(Protocol.STREAM_AUDIO_PCM16, 0, ptsUs, chunk, 0, read)
        }
    }

    private fun startStatsLoop() {
        statsThread = Thread({
            var pingCounter = 0
            while (running.get()) {
                try {
                    Thread.sleep(1000)
                } catch (_: InterruptedException) {
                    break
                }
                if (!running.get()) break
                val s = session ?: break
                val bytes = s.consumeBytesSent()
                val kbps = ((bytes * 8L) / 1000L).toInt()
                val fps = framesSentInWindow.getAndSet(0)
                pingCounter++
                if (pingCounter % 2 == 0) s.sendPing()
                CastState.update(
                    ProjectionStatus.Casting(
                        targetName = targetName,
                        targetHost = targetHost,
                        fingerprintShort = targetFingerprintShort,
                        width = streamWidth,
                        height = streamHeight,
                        fps = fps,
                        bitrateKbps = kbps,
                        rttMs = s.rttMs,
                        audioActive = audioActive,
                        audioCodec = activeAudioCodec
                    )
                )
            }
        }, "NC-Stats").apply {
            isDaemon = true
            start()
        }
    }

    private fun registerUnlockReceiver() {
        if (unlockReceiverRegistered) return
        val filter = IntentFilter(Intent.ACTION_USER_PRESENT)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(unlockReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            registerReceiver(unlockReceiver, filter)
        }
        unlockReceiverRegistered = true
    }

    private fun unregisterUnlockReceiver() {
        if (!unlockReceiverRegistered) return
        runCatching { unregisterReceiver(unlockReceiver) }
        unlockReceiverRegistered = false
    }

    private fun reconnectSessionOnUnlock() {
        val proj = mediaProjection ?: return
        val host = targetHost
        val name = targetName
        val port = lastPort
        val hostId = lastHostId
        if (host.isBlank()) return

        updateNotification("Reconnecting to $name…")
        Thread({
            val s = CastSession(
                host = host,
                tcpPort = port,
                trustStore = TrustStore(this),
                onKeyframeRequested = { requestKeyframe() },
                onRemoteStop = { mainHandler.post { stopProjection(null) } }
            )
            val res = s.connectAndAuthenticate(name, hostId, null)
            if (res is CastSession.ConnectResult.Ready && running.get() && mediaProjection === proj) {
                session = s
                val settings = CastSettings.load(this)
                s.sendStartStream(
                    width = streamWidth,
                    height = streamHeight,
                    fps = streamFps,
                    videoCodec = "h264",
                    audioCodec = if (audioActive) activeAudioCodec else "off",
                    audioRate = SAMPLE_RATE,
                    audioChannels = CHANNELS,
                    bitrateKbps = settings.bitrateMbps * 1000,
                    bufferMs = settings.bufferMs
                )
                requestKeyframe()
                updateNotification("Casting securely to $name • ${streamWidth}×${streamHeight}")
            } else {
                s.close()
                mainHandler.post { stopProjection(null) }
            }
        }, "NC-UnlockReconnect").apply { isDaemon = true; start() }
    }

    private fun postQuickStartNotification(name: String, host: String, port: Int, hostId: String) {
        if (host.isBlank()) return
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS)
            != PackageManager.PERMISSION_GRANTED
        ) return

        val quickIntent = Intent(this, MainActivity::class.java).apply {
            action = MainActivity.ACTION_QUICK_CAST
            flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
            putExtra(EXTRA_HOST, host)
            putExtra(EXTRA_PORT, port)
            putExtra(EXTRA_NAME, name)
            putExtra(EXTRA_HOST_ID, hostId)
        }
        val pi = PendingIntent.getActivity(
            this, 2, quickIntent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val notif = NotificationCompat.Builder(this, NothingCastApp.CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_menu_share)
            .setContentTitle("NothingCast")
            .setContentText("Tap Start to project to $name")
            .setAutoCancel(true)
            .setSilent(true)
            .setContentIntent(pi)
            .addAction(0, "Start", pi)
            .build()
        getSystemService(android.app.NotificationManager::class.java).notify(QUICK_START_NOTIF_ID, notif)
    }

    private fun stopProjection(errorMessage: String?) {
        val lastN = targetName
        val lastH = targetHost
        val lastP = lastPort
        val lastId = lastHostId
        val oldSession = session
        session = null
        if (oldSession != null) {
            Thread({
                runCatching { oldSession.sendStopStream() }
                runCatching { oldSession.close() }
            }, "NC-Stop").apply { isDaemon = true; start() }
        }
        stopInternal()
        if (errorMessage == null || errorMessage == "Stopped") {
            CastState.update(ProjectionStatus.Idle)
            postQuickStartNotification(lastN, lastH, lastP, lastId)
        } else {
            CastState.update(ProjectionStatus.Error(errorMessage))
        }
        stopSelfInternal()
    }

    private fun stopInternal() {
        running.set(false)
        unregisterUnlockReceiver()
        runCatching { statsThread?.interrupt() }
        statsThread = null

        val proj = mediaProjection
        mediaProjection = null
        runCatching { proj?.unregisterCallback(projectionCallback) }
        runCatching { proj?.stop() }

        runCatching { virtualDisplay?.release() }
        virtualDisplay = null

        runCatching { audioRecord?.stop() }
        runCatching { audioRecord?.release() }
        audioRecord = null

        runCatching { audioEncoder?.stop() }
        runCatching { audioEncoder?.release() }
        audioEncoder = null

        runCatching { videoEncoder?.stop() }
        runCatching { videoEncoder?.release() }
        videoEncoder = null

        runCatching { inputSurface?.release() }
        inputSurface = null

        session?.close()
        session = null
        cachedSpsPps = null

        runCatching { if (wakeLock?.isHeld == true) wakeLock?.release() }
        wakeLock = null
    }

    private fun stopSelfInternal() {
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    override fun onDestroy() {
        stopInternal()
        super.onDestroy()
    }

    private fun buildNotification(text: String): Notification {
        val openIntent = PendingIntent.getActivity(
            this, 0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val stopIntent = PendingIntent.getService(
            this, 1,
            Intent(this, ProjectionService::class.java).setAction(ACTION_STOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        return NotificationCompat.Builder(this, NothingCastApp.CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_menu_share)
            .setContentTitle("NothingCast • E2E Encrypted")
            .setContentText(text)
            .setOngoing(true)
            .setSilent(true)
            .setContentIntent(openIntent)
            .addAction(0, "Stop", stopIntent)
            .setForegroundServiceBehavior(NotificationCompat.FOREGROUND_SERVICE_IMMEDIATE)
            .build()
    }

    private fun updateNotification(text: String) {
        val nm = getSystemService(android.app.NotificationManager::class.java)
        nm.notify(NOTIFICATION_ID, buildNotification(text))
    }

    companion object {
        private const val TAG = "NothingCastService"
        private const val NOTIFICATION_ID = 1001
        private const val QUICK_START_NOTIF_ID = 1002
        private const val SAMPLE_RATE = 48_000
        private const val CHANNELS = 2

        const val ACTION_START = "com.nothingcast.app.START"
        const val ACTION_STOP = "com.nothingcast.app.STOP"
        const val EXTRA_RESULT_CODE = "result_code"
        const val EXTRA_PROJECTION_DATA = "projection_data"
        const val EXTRA_HOST = "host"
        const val EXTRA_PORT = "port"
        const val EXTRA_NAME = "name"
        const val EXTRA_HOST_ID = "host_id"
        const val EXTRA_PIN = "pin"

        fun start(
            context: Context,
            resultCode: Int,
            data: Intent,
            host: String,
            port: Int,
            name: String,
            hostId: String,
            pin: String?
        ) {
            val intent = Intent(context, ProjectionService::class.java).apply {
                action = ACTION_START
                putExtra(EXTRA_RESULT_CODE, resultCode)
                putExtra(EXTRA_PROJECTION_DATA, data)
                putExtra(EXTRA_HOST, host)
                putExtra(EXTRA_PORT, port)
                putExtra(EXTRA_NAME, name)
                putExtra(EXTRA_HOST_ID, hostId)
                if (!pin.isNullOrBlank()) putExtra(EXTRA_PIN, pin)
            }
            ContextCompat.startForegroundService(context, intent)
        }

        fun stop(context: Context) {
            context.startService(Intent(context, ProjectionService::class.java).setAction(ACTION_STOP))
        }
    }
}
