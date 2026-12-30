package com.nothingcast.app.net

import android.util.Base64
import android.util.Log
import com.nothingcast.app.crypto.CryptoCore
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * Manages the E2E-encrypted TCP control channel (47820) and dedicated reliable
 * frame-level E2E-encrypted TCP media transport (47821) for zero packet loss,
 * zero smear, and minimal AES-GCM CPU overhead.
 */
class CastSession(
    private val host: String,
    private val tcpPort: Int,
    private val trustStore: TrustStore,
    private val onKeyframeRequested: () -> Unit,
    private val onRemoteStop: () -> Unit
) {
    sealed class ConnectResult {
        data class Ready(val laptop: PairedLaptop, val mediaPort: Int, val rttMs: Int) : ConnectResult()
        data class Failed(
            val reason: String,
            val needsPairing: Boolean = false,
            val lockoutSec: Int = 0
        ) : ConnectResult()
    }

    private val closed = AtomicBoolean(false)
    private var tcpSocket: Socket? = null
    private var tcpIn: DataInputStream? = null
    private var tcpOut: DataOutputStream? = null

    private var mediaSocket: Socket? = null
    private var mediaOut: BufferedOutputStream? = null
    @Volatile var mediaPort: Int = Protocol.DEFAULT_UDP_PORT
        private set

    private var ctrlEnc: CryptoCore.AesGcmCipher? = null
    private var ctrlDec: CryptoCore.AesGcmCipher? = null
    private var mediaEnc: CryptoCore.AesGcmCipher? = null
    private var noncePrefC2S: ByteArray = ByteArray(4)
    private var noncePrefS2C: ByteArray = ByteArray(4)

    private val ctrlSendSeq = AtomicLong(0L)
    private val mediaSendSeq = AtomicLong(1L)
    private val bytesSent = AtomicLong(0L)
    private var lastPingSentMs = 0L
    @Volatile var rttMs: Int = 0
        private set

    private val mediaLock = Any()
    private var mediaCtBuf = ByteArray(512 * 1024)
    private val mediaHdrBuf = ByteArray(Protocol.MEDIA_HEADER_SIZE)

    private val ctrlSendLock = Any()
    private var readerThread: Thread? = null

    var pairedLaptop: PairedLaptop? = null
        private set

    fun connectAndAuthenticate(
        expectedName: String,
        expectedHostId: String,
        pin: String?
    ): ConnectResult {
        return try {
            val identity = CryptoCore.loadOrCreateIdentity()
            val socket = Socket()
            socket.tcpNoDelay = true
            socket.soTimeout = 10000
            socket.connect(InetSocketAddress(host, tcpPort), 5000)
            tcpSocket = socket
            val input = DataInputStream(BufferedInputStream(socket.getInputStream()))
            val output = DataOutputStream(BufferedOutputStream(socket.getOutputStream()))
            tcpIn = input
            tcpOut = output

            val (ephKp, ephC) = CryptoCore.generateEphemeralEcdh()
            val mode = if (!pin.isNullOrEmpty()) Protocol.MODE_PAIR else Protocol.MODE_RESUME

            // 1. CLIENT_HELLO
            val ch = ByteArray(1 + 1 + 65 + 65)
            ch[0] = Protocol.VERSION
            ch[1] = mode
            System.arraycopy(ephC, 0, ch, 2, 65)
            System.arraycopy(identity.publicPoint, 0, ch, 67, 65)
            Protocol.writeHandshakeFrame(output, Protocol.HS_CLIENT_HELLO, ch)

            // 2. SERVER_HELLO
            val shFrame = Protocol.readHandshakeFrame(input)
            if (shFrame.type != Protocol.HS_SERVER_HELLO || shFrame.payload.size != 132) {
                return ConnectResult.Failed("Invalid handshake response from PC")
            }
            val sVer = shFrame.payload[0]
            val sStatus = shFrame.payload[1]
            if (sVer != Protocol.VERSION) return ConnectResult.Failed("Protocol version mismatch")
            if (sStatus == Protocol.STATUS_ERR_UNPAIRED) {
                return ConnectResult.Failed("Pairing required", needsPairing = true)
            }
            if (sStatus == Protocol.STATUS_ERR_BUSY) {
                return ConnectResult.Failed("PC is already connected to another device")
            }
            if (sStatus != Protocol.STATUS_OK) {
                return ConnectResult.Failed("PC rejected connection ($sStatus)")
            }

            val ephS = shFrame.payload.copyOfRange(2, 67)
            val idPubS = shFrame.payload.copyOfRange(67, 132)
            val serverFp = CryptoCore.sha256Hex(idPubS)

            // 3. ECDH P-256 shared secret
            val sharedSecret = CryptoCore.computeEcdhSecret(ephKp.private, ephS)

            // 4. Authenticate peer
            val serverAuth = Protocol.readHandshakeFrame(input)
            if (serverAuth.type == Protocol.HS_AUTH_FAIL) {
                val p = serverAuth.payload
                return if (p.size >= 3 && p[0] == 0x02.toByte()) {
                    val sec = ((p[1].toInt() and 0xFF) shl 8) or (p[2].toInt() and 0xFF)
                    ConnectResult.Failed("Too many wrong PINs — try again in ${sec}s", needsPairing = true, lockoutSec = sec)
                } else {
                    ConnectResult.Failed("Wrong PIN entered — check your laptop", needsPairing = true)
                }
            }
            if (serverAuth.type != Protocol.HS_SERVER_AUTH) {
                return ConnectResult.Failed("Unexpected auth frame")
            }

            if (mode == Protocol.MODE_PAIR) {
                val pairKey = CryptoCore.derivePairKey(sharedSecret, pin!!)
                val sData = "S".toByteArray() + ephS + ephC + idPubS
                val expectedS = CryptoCore.hmacSha256(pairKey, sData)
                if (!CryptoCore.constantTimeEquals(expectedS, serverAuth.payload)) {
                    Protocol.writeHandshakeFrame(output, Protocol.HS_AUTH_FAIL, byteArrayOf(1))
                    return ConnectResult.Failed("Wrong PIN entered — check the PIN on your laptop", needsPairing = true)
                }
                val cData = "C".toByteArray() + ephC + ephS + identity.publicPoint
                val clientAuth = CryptoCore.hmacSha256(pairKey, cData)
                Protocol.writeHandshakeFrame(output, Protocol.HS_CLIENT_AUTH, clientAuth)
            } else {
                val pinned = trustStore.findByFingerprintPrefix(serverFp)
                    ?: return ConnectResult.Failed("PC identity changed — please pair again", needsPairing = true)
                val transcript = "NC-v1-resume".toByteArray() + ephC + ephS + identity.publicPoint + idPubS
                if (!CryptoCore.verifyRaw64(pinned.pubKeyPoint, transcript, serverAuth.payload)) {
                    Protocol.writeHandshakeFrame(output, Protocol.HS_AUTH_FAIL, byteArrayOf(1))
                    return ConnectResult.Failed("PC signature verification failed", needsPairing = true)
                }
                val sig = CryptoCore.signRaw64(identity.privateKey, transcript)
                Protocol.writeHandshakeFrame(output, Protocol.HS_CLIENT_AUTH, sig)
            }

            val done = Protocol.readHandshakeFrame(input)
            if (done.type != Protocol.HS_AUTH_OK) {
                return ConnectResult.Failed(
                    if (mode == Protocol.MODE_PAIR) "Incorrect PIN — check the PIN on your laptop"
                    else "PC refused resume — pair again",
                    needsPairing = true
                )
            }

            // 5. Derive session keys (forward secrecy)
            val keys = CryptoCore.deriveSessionKeys(sharedSecret, ephC, ephS)
            noncePrefC2S = keys.noncePrefC2S
            noncePrefS2C = keys.noncePrefS2C
            ctrlEnc = CryptoCore.AesGcmCipher(keys.keyC2S)
            ctrlDec = CryptoCore.AesGcmCipher(keys.keyS2C)
            mediaEnc = CryptoCore.AesGcmCipher(keys.keyC2S)

            // 6. Connect dedicated reliable TCP media socket (port 47821)
            val mSock = Socket().apply {
                tcpNoDelay = true
                sendBufferSize = 4 * 1024 * 1024
                trafficClass = 0x80 // AF41 high-throughput multimedia
                connect(InetSocketAddress(host, mediaPort), 5000)
            }
            mediaSocket = mSock
            mediaOut = BufferedOutputStream(mSock.getOutputStream(), 128 * 1024)

            val savedLaptop = PairedLaptop(
                fingerprint = serverFp,
                name = expectedName,
                hostId = expectedHostId,
                lastHost = host,
                lastPort = tcpPort,
                pubKeyPointBase64 = Base64.encodeToString(idPubS, Base64.NO_WRAP),
                pairedAtMs = System.currentTimeMillis()
            )
            trustStore.save(savedLaptop)
            pairedLaptop = savedLaptop

            socket.soTimeout = 0
            startControlReader()
            lastPingSentMs = System.currentTimeMillis()
            sendControl(Protocol.MSG_PING, JSONObject().put("t", lastPingSentMs))

            ConnectResult.Ready(savedLaptop, mediaPort, rttMs)
        } catch (e: Exception) {
            Log.e(TAG, "Connect failed", e)
            close()
            ConnectResult.Failed(e.message ?: "Connection failed")
        }
    }

    fun sendStartStream(
        width: Int,
        height: Int,
        fps: Int,
        videoCodec: String,
        audioCodec: String,
        audioRate: Int,
        audioChannels: Int,
        bitrateKbps: Int,
        bufferMs: Int
    ) {
        val obj = JSONObject().apply {
            put("width", width)
            put("height", height)
            put("fps", fps)
            put("videoCodec", videoCodec)
            put("audioCodec", audioCodec)
            put("audioRate", audioRate)
            put("audioChannels", audioChannels)
            put("bitrateKbps", bitrateKbps)
            put("bufferMs", bufferMs)
        }
        sendControl(Protocol.MSG_START_STREAM, obj)
    }

    fun sendStopStream() {
        runCatching { sendControl(Protocol.MSG_STOP_STREAM, JSONObject()) }
    }

    fun sendPing() {
        lastPingSentMs = System.currentTimeMillis()
        runCatching { sendControl(Protocol.MSG_PING, JSONObject().put("t", lastPingSentMs)) }
    }

    fun consumeBytesSent(): Long = bytesSent.getAndSet(0L)

    /**
     * Encrypts and sends ONE complete video access unit or audio frame with a single
     * hardware-accelerated AES-256-GCM call over the reliable TCP media channel.
     */
    fun sendMediaFrame(
        streamType: Byte,
        flags: Byte,
        ptsUs: Long,
        data: ByteArray,
        offset: Int,
        length: Int
    ) {
        if (closed.get() || length <= 0) return
        val out = mediaOut ?: return
        val enc = mediaEnc ?: return

        synchronized(mediaLock) {
            val needCt = length + Protocol.TAG_SIZE
            if (mediaCtBuf.size < needCt) mediaCtBuf = ByteArray(needCt + 131072)

            val seq = mediaSendSeq.getAndIncrement() or Protocol.MEDIA_SEQ_HIGH_BIT
            val bb = ByteBuffer.wrap(mediaHdrBuf, 0, Protocol.MEDIA_HEADER_SIZE)
            bb.put(streamType)
            bb.put(flags)
            bb.putLong(seq)
            bb.putLong(ptsUs)
            bb.putInt(needCt)

            val nonce = CryptoCore.buildNonce(noncePrefC2S, seq)
            val ctLen = enc.encryptInto(
                nonce, mediaHdrBuf, data, offset, length, mediaCtBuf, 0
            )
            try {
                out.write(mediaHdrBuf, 0, Protocol.MEDIA_HEADER_SIZE)
                out.write(mediaCtBuf, 0, ctLen)
                out.flush()
                bytesSent.addAndGet((Protocol.MEDIA_HEADER_SIZE + ctLen).toLong())
            } catch (e: Exception) {
                if (!closed.get()) {
                    Log.w(TAG, "Media send failed: ${e.message}")
                    onRemoteStop()
                }
            }
        }
    }

    private fun sendControl(msgType: Byte, json: JSONObject) {
        synchronized(ctrlSendLock) {
            if (closed.get()) return
            val out = tcpOut ?: return
            val enc = ctrlEnc ?: return
            val jsonBytes = json.toString().toByteArray(Charsets.UTF_8)
            val plain = ByteArray(1 + jsonBytes.size)
            plain[0] = msgType
            System.arraycopy(jsonBytes, 0, plain, 1, jsonBytes.size)

            val seq = ctrlSendSeq.getAndIncrement()
            val bodyLen = plain.size + Protocol.TAG_SIZE
            val aad = ByteBuffer.allocate(12).putLong(seq).putInt(bodyLen).array()
            val nonce = CryptoCore.buildNonce(noncePrefC2S, seq)
            val ct = enc.encrypt(nonce, plain, aad)

            out.write(aad)
            out.write(ct)
            out.flush()
        }
    }

    private fun startControlReader() {
        readerThread = Thread({
            val input = tcpIn ?: return@Thread
            val dec = ctrlDec ?: return@Thread
            try {
                while (!closed.get()) {
                    val aad = ByteArray(12)
                    input.readFully(aad)
                    val bb = ByteBuffer.wrap(aad)
                    val seq = bb.long
                    val bodyLen = bb.int
                    if (bodyLen < Protocol.TAG_SIZE || bodyLen > 1024 * 1024) break
                    val ct = ByteArray(bodyLen)
                    input.readFully(ct)
                    val nonce = CryptoCore.buildNonce(noncePrefS2C, seq)
                    val plain = dec.decrypt(nonce, ct, aad)
                    if (plain.isEmpty()) continue
                    val msgType = plain[0]
                    val payload = String(plain, 1, plain.size - 1, Charsets.UTF_8)
                    handleControlMessage(msgType, payload)
                }
            } catch (e: Exception) {
                if (!closed.get()) {
                    Log.i(TAG, "Control channel closed: ${e.message}")
                    onRemoteStop()
                }
            }
        }, "NC-ControlReader").apply {
            isDaemon = true
            start()
        }
    }

    private fun handleControlMessage(msgType: Byte, payload: String) {
        when (msgType) {
            Protocol.MSG_STREAM_READY -> {
                val o = JSONObject(payload)
                mediaPort = o.optInt("udpPort", Protocol.DEFAULT_UDP_PORT)
                Log.i(TAG, "Stream ready on port $mediaPort")
            }
            Protocol.MSG_REQ_KEYFRAME -> onKeyframeRequested()
            Protocol.MSG_PING -> {
                val o = JSONObject(payload)
                runCatching { sendControl(Protocol.MSG_PONG, JSONObject().put("t", o.optLong("t", 0L))) }
            }
            Protocol.MSG_PONG -> {
                val now = System.currentTimeMillis()
                val o = JSONObject(payload)
                val sent = o.optLong("t", lastPingSentMs)
                if (sent > 0) rttMs = (now - sent).toInt().coerceAtLeast(0)
            }
            Protocol.MSG_STOP_STREAM -> onRemoteStop()
            Protocol.MSG_UNPAIR -> {
                pairedLaptop?.let { trustStore.remove(it.fingerprint) }
                onRemoteStop()
            }
        }
    }

    fun isClosed(): Boolean = closed.get()

    fun close() {
        if (closed.getAndSet(true)) return
        runCatching { mediaOut?.close() }
        runCatching { mediaSocket?.close() }
        runCatching { tcpSocket?.close() }
        mediaOut = null
        mediaSocket = null
        tcpSocket = null
    }

    /**
     * Validates a 6-digit pairing PIN and saves the trusted laptop key BEFORE
     * triggering Android's "Start now" screen-capture prompt.
     */
    fun verifyAndPairOnly(expectedName: String, expectedHostId: String, pin: String): ConnectResult {
        return try {
            val identity = CryptoCore.loadOrCreateIdentity()
            val socket = Socket()
            socket.tcpNoDelay = true
            socket.soTimeout = 6000
            socket.connect(InetSocketAddress(host, tcpPort), 5000)
            val input = DataInputStream(BufferedInputStream(socket.getInputStream()))
            val output = DataOutputStream(BufferedOutputStream(socket.getOutputStream()))

            val (ephKp, ephC) = CryptoCore.generateEphemeralEcdh()
            val ch = ByteArray(1 + 1 + 65 + 65)
            ch[0] = Protocol.VERSION
            ch[1] = Protocol.MODE_PAIR
            System.arraycopy(ephC, 0, ch, 2, 65)
            System.arraycopy(identity.publicPoint, 0, ch, 67, 65)
            Protocol.writeHandshakeFrame(output, Protocol.HS_CLIENT_HELLO, ch)

            val shFrame = Protocol.readHandshakeFrame(input)
            if (shFrame.type != Protocol.HS_SERVER_HELLO || shFrame.payload.size != 132) {
                socket.close(); return ConnectResult.Failed("Invalid response from PC", needsPairing = true)
            }
            if (shFrame.payload[0] != Protocol.VERSION || shFrame.payload[1] != Protocol.STATUS_OK) {
                socket.close(); return ConnectResult.Failed("PC busy or unavailable", needsPairing = true)
            }
            val ephS = shFrame.payload.copyOfRange(2, 67)
            val idPubS = shFrame.payload.copyOfRange(67, 132)
            val serverFp = CryptoCore.sha256Hex(idPubS)
            val sharedSecret = CryptoCore.computeEcdhSecret(ephKp.private, ephS)

            val serverAuth = Protocol.readHandshakeFrame(input)
            if (serverAuth.type == Protocol.HS_AUTH_FAIL) {
                val p = serverAuth.payload
                socket.close()
                return if (p.size >= 3 && p[0] == 0x02.toByte()) {
                    val sec = ((p[1].toInt() and 0xFF) shl 8) or (p[2].toInt() and 0xFF)
                    ConnectResult.Failed("Too many wrong PINs — try again in ${sec}s", needsPairing = true, lockoutSec = sec)
                } else {
                    ConnectResult.Failed("Wrong PIN entered — check your laptop", needsPairing = true)
                }
            }
            if (serverAuth.type != Protocol.HS_SERVER_AUTH) {
                socket.close(); return ConnectResult.Failed("Unexpected pairing response", needsPairing = true)
            }

            val pairKey = CryptoCore.derivePairKey(sharedSecret, pin)
            val expectedS = CryptoCore.hmacSha256(pairKey, "S".toByteArray() + ephS + ephC + idPubS)
            if (!CryptoCore.constantTimeEquals(expectedS, serverAuth.payload)) {
                Protocol.writeHandshakeFrame(output, Protocol.HS_AUTH_FAIL, byteArrayOf(1))
                // Read optional server lockout response so attempt #3 immediately starts the countdown!
                val lockSec = runCatching {
                    val reply = Protocol.readHandshakeFrame(input)
                    if (reply.type == Protocol.HS_AUTH_FAIL && reply.payload.size >= 3 && reply.payload[0] == 0x02.toByte()) {
                        ((reply.payload[1].toInt() and 0xFF) shl 8) or (reply.payload[2].toInt() and 0xFF)
                    } else 0
                }.getOrDefault(0)
                socket.close()
                return if (lockSec > 0) {
                    ConnectResult.Failed("Too many wrong PINs — try again in ${lockSec}s", needsPairing = true, lockoutSec = lockSec)
                } else {
                    ConnectResult.Failed("Wrong PIN entered — check the PIN on your laptop", needsPairing = true)
                }
            }
            val clientAuth = CryptoCore.hmacSha256(pairKey, "C".toByteArray() + ephC + ephS + identity.publicPoint)
            Protocol.writeHandshakeFrame(output, Protocol.HS_CLIENT_AUTH, clientAuth)

            val done = Protocol.readHandshakeFrame(input)
            socket.close()
            if (done.type != Protocol.HS_AUTH_OK) {
                return ConnectResult.Failed("Wrong PIN entered — check the PIN on your laptop", needsPairing = true)
            }
            val savedLaptop = PairedLaptop(
                fingerprint = serverFp,
                name = expectedName,
                hostId = expectedHostId,
                lastHost = host,
                lastPort = tcpPort,
                pubKeyPointBase64 = Base64.encodeToString(idPubS, Base64.NO_WRAP),
                pairedAtMs = System.currentTimeMillis()
            )
            trustStore.save(savedLaptop)
            ConnectResult.Ready(savedLaptop, Protocol.DEFAULT_UDP_PORT, 0)
        } catch (e: Exception) {
            ConnectResult.Failed(e.message ?: "Unable to reach laptop", needsPairing = true)
        }
    }

    companion object {
        private const val TAG = "NothingCastSession"
    }
}
