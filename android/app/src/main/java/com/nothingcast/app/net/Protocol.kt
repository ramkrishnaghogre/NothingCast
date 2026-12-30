package com.nothingcast.app.net

import android.net.Uri
import java.io.DataInputStream
import java.io.DataOutputStream

object Protocol {
    const val VERSION: Byte = 0x01
    const val DISCOVERY_PORT = 47819
    const val DEFAULT_TCP_PORT = 47820
    const val DEFAULT_UDP_PORT = 47821
    const val MDNS_SERVICE_TYPE = "_nothingcast._tcp."

    // Handshake frame types
    const val HS_CLIENT_HELLO: Byte = 0x01
    const val HS_SERVER_HELLO: Byte = 0x02
    const val HS_SERVER_AUTH: Byte = 0x03
    const val HS_CLIENT_AUTH: Byte = 0x04
    const val HS_AUTH_OK: Byte = 0x05
    const val HS_AUTH_FAIL: Byte = 0x06

    const val MODE_PAIR: Byte = 0x01
    const val MODE_RESUME: Byte = 0x02

    const val STATUS_OK: Byte = 0x00
    const val STATUS_ERR_UNPAIRED: Byte = 0x01
    const val STATUS_ERR_BUSY: Byte = 0x02
    const val STATUS_ERR_VERSION: Byte = 0x03

    // Encrypted control message types
    const val MSG_START_STREAM: Byte = 0x10
    const val MSG_STREAM_READY: Byte = 0x11
    const val MSG_REQ_KEYFRAME: Byte = 0x12
    const val MSG_STOP_STREAM: Byte = 0x13
    const val MSG_PING: Byte = 0x14
    const val MSG_PONG: Byte = 0x15
    const val MSG_UNPAIR: Byte = 0x16

    // UDP media constants
    const val STREAM_VIDEO_H264: Byte = 0x01
    const val STREAM_AUDIO_OPUS: Byte = 0x02
    const val STREAM_AUDIO_AAC: Byte = 0x03
    const val STREAM_AUDIO_PCM16: Byte = 0x04

    const val FLAG_KEYFRAME: Byte = 0x01
    const val FLAG_CONFIG: Byte = 0x02
    const val FLAG_END_OF_FRAME: Byte = 0x04

    // Media frame header on dedicated reliable TCP media socket (port 47821)
    // [uint8 streamType][uint8 flags][uint64_be seq][uint64_be ptsUs][uint32_be ctLen][ciphertext + 16B tag]
    const val MEDIA_HEADER_SIZE = 22
    const val TAG_SIZE = 16
    const val MEDIA_SEQ_HIGH_BIT = 0x4000000000000000L

    const val UDP_HEADER_SIZE = 20
    const val UDP_TAG_SIZE = 16
    const val MAX_UDP_PAYLOAD = 1200
    const val UDP_SEQ_HIGH_BIT = Long.MIN_VALUE

    data class HandshakeFrame(val type: Byte, val payload: ByteArray)

    fun readHandshakeFrame(input: DataInputStream): HandshakeFrame {
        val type = input.readByte()
        val len = input.readUnsignedShort()
        val payload = ByteArray(len)
        input.readFully(payload)
        return HandshakeFrame(type, payload)
    }

    fun writeHandshakeFrame(output: DataOutputStream, type: Byte, payload: ByteArray) {
        output.writeByte(type.toInt())
        output.writeShort(payload.size)
        output.write(payload)
        output.flush()
    }

    data class PairingUri(
        val host: String,
        val tcpPort: Int,
        val hostId: String,
        val fingerprint: String,
        val pin: String,
        val name: String
    )

    fun parsePairingUri(raw: String): PairingUri? {
        return try {
            val uri = Uri.parse(raw.trim())
            if (uri.scheme != "nothingcast" || uri.host != "pair") return null
            val host = uri.getQueryParameter("h") ?: return null
            val port = uri.getQueryParameter("p")?.toIntOrNull() ?: DEFAULT_TCP_PORT
            val id = uri.getQueryParameter("id") ?: ""
            val fp = uri.getQueryParameter("fp")?.lowercase() ?: ""
            val pin = uri.getQueryParameter("pin") ?: ""
            val name = uri.getQueryParameter("n") ?: host
            PairingUri(host, port, id, fp, pin, name)
        } catch (_: Exception) {
            null
        }
    }
}
