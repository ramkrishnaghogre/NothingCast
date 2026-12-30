package com.nothingcast.app.crypto

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import java.math.BigInteger
import java.nio.ByteBuffer
import java.security.AlgorithmParameters
import java.security.KeyFactory
import java.security.KeyPair
import java.security.KeyPairGenerator
import java.security.KeyStore
import java.security.MessageDigest
import java.security.PrivateKey
import java.security.PublicKey
import java.security.Signature
import java.security.interfaces.ECPublicKey
import java.security.spec.ECGenParameterSpec
import java.security.spec.ECParameterSpec
import java.security.spec.ECPoint
import java.security.spec.ECPublicKeySpec
import java.util.Arrays
import javax.crypto.Cipher
import javax.crypto.KeyAgreement
import javax.crypto.Mac
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec

/**
 * Native hardware-accelerated cryptographic primitives matching Windows CNG byte-for-byte.
 * - ECDH P-256 (secp256r1) uncompressed points (65 bytes: 0x04 || X || Y)
 * - ECDSA P-256 + SHA-256 IEEE P1363 raw signatures (64 bytes: r || s)
 * - HKDF-SHA256 & HMAC-SHA256
 * - AES-256-GCM (12-byte nonce, 16-byte tag)
 */
object CryptoCore {

    private const val IDENTITY_ALIAS = "nothingcast_identity_p256"
    private const val ANDROID_KEYSTORE = "AndroidKeyStore"
    private val P256_SPEC: ECParameterSpec by lazy {
        val params = AlgorithmParameters.getInstance("EC")
        params.init(ECGenParameterSpec("secp256r1"))
        params.getParameterSpec(ECParameterSpec::class.java)
    }

    data class IdentityKey(
        val privateKey: PrivateKey,
        val publicKey: PublicKey,
        val publicPoint: ByteArray,
        val fingerprintHex: String
    )

    data class SessionKeys(
        val keyC2S: ByteArray,
        val keyS2C: ByteArray,
        val noncePrefC2S: ByteArray,
        val noncePrefS2C: ByteArray
    )

    fun loadOrCreateIdentity(): IdentityKey {
        val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
        val entry = ks.getEntry(IDENTITY_ALIAS, null) as? KeyStore.PrivateKeyEntry
        val kp = if (entry != null) {
            KeyPair(entry.certificate.publicKey, entry.privateKey)
        } else {
            val kpg = KeyPairGenerator.getInstance(KeyProperties.KEY_ALGORITHM_EC, ANDROID_KEYSTORE)
            kpg.initialize(
                KeyGenParameterSpec.Builder(
                    IDENTITY_ALIAS,
                    KeyProperties.PURPOSE_SIGN or KeyProperties.PURPOSE_VERIFY
                )
                    .setAlgorithmParameterSpec(ECGenParameterSpec("secp256r1"))
                    .setDigests(KeyProperties.DIGEST_SHA256)
                    .build()
            )
            kpg.generateKeyPair()
        }
        val pt = encodeUncompressedPoint(kp.public as ECPublicKey)
        return IdentityKey(kp.private, kp.public, pt, sha256Hex(pt))
    }

    fun generateEphemeralEcdh(): Pair<KeyPair, ByteArray> {
        val kpg = KeyPairGenerator.getInstance("EC")
        kpg.initialize(ECGenParameterSpec("secp256r1"))
        val kp = kpg.generateKeyPair()
        return kp to encodeUncompressedPoint(kp.public as ECPublicKey)
    }

    fun computeEcdhSecret(myPriv: PrivateKey, peerPoint: ByteArray): ByteArray {
        val peerPub = decodeUncompressedPoint(peerPoint)
        val ka = KeyAgreement.getInstance("ECDH")
        ka.init(myPriv)
        ka.doPhase(peerPub, true)
        return ka.generateSecret() // 32 bytes for P-256
    }

    fun deriveSessionKeys(sharedSecret: ByteArray, ephC: ByteArray, ephS: ByteArray): SessionKeys {
        val salt = ephC + ephS
        return SessionKeys(
            keyC2S = hkdfSha256(sharedSecret, salt, "NC-v1-C2S-key".toByteArray(), 32),
            keyS2C = hkdfSha256(sharedSecret, salt, "NC-v1-S2C-key".toByteArray(), 32),
            noncePrefC2S = hkdfSha256(sharedSecret, salt, "NC-v1-C2S-np".toByteArray(), 4),
            noncePrefS2C = hkdfSha256(sharedSecret, salt, "NC-v1-S2C-np".toByteArray(), 4)
        )
    }

    fun derivePairKey(sharedSecret: ByteArray, pin: String): ByteArray {
        val salt = "NothingCast-v1-pair".toByteArray(Charsets.UTF_8) + pin.toByteArray(Charsets.UTF_8)
        return hkdfSha256(sharedSecret, salt, "pair-auth".toByteArray(Charsets.UTF_8), 32)
    }

    fun encodeUncompressedPoint(pub: ECPublicKey): ByteArray {
        val out = ByteArray(65)
        out[0] = 0x04
        copyFixed32(pub.w.affineX, out, 1)
        copyFixed32(pub.w.affineY, out, 33)
        return out
    }

    fun decodeUncompressedPoint(bytes: ByteArray): ECPublicKey {
        require(bytes.size == 65 && bytes[0] == 0x04.toByte()) { "Invalid P-256 point" }
        val x = BigInteger(1, bytes.copyOfRange(1, 33))
        val y = BigInteger(1, bytes.copyOfRange(33, 65))
        val spec = ECPublicKeySpec(ECPoint(x, y), P256_SPEC)
        return KeyFactory.getInstance("EC").generatePublic(spec) as ECPublicKey
    }

    fun signRaw64(priv: PrivateKey, message: ByteArray): ByteArray {
        val sig = Signature.getInstance("SHA256withECDSA")
        sig.initSign(priv)
        sig.update(message)
        return derToRaw64(sig.sign())
    }

    fun verifyRaw64(pubPoint: ByteArray, message: ByteArray, raw64: ByteArray): Boolean {
        if (raw64.size != 64) return false
        return try {
            val pub = decodeUncompressedPoint(pubPoint)
            val sig = Signature.getInstance("SHA256withECDSA")
            sig.initVerify(pub)
            sig.update(message)
            sig.verify(raw64ToDer(raw64))
        } catch (_: Exception) {
            false
        }
    }

    fun hmacSha256(key: ByteArray, data: ByteArray): ByteArray {
        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(key, "HmacSHA256"))
        return mac.doFinal(data)
    }

    fun hkdfSha256(ikm: ByteArray, salt: ByteArray, info: ByteArray, length: Int): ByteArray {
        val actualSalt = if (salt.isEmpty()) ByteArray(32) else salt
        val prk = hmacSha256(actualSalt, ikm)
        val okm = ByteArray(length)
        var t = ByteArray(0)
        var pos = 0
        var counter = 1
        while (pos < length) {
            val input = ByteArray(t.size + info.size + 1)
            System.arraycopy(t, 0, input, 0, t.size)
            System.arraycopy(info, 0, input, t.size, info.size)
            input[input.size - 1] = counter.toByte()
            t = hmacSha256(prk, input)
            val copy = minOf(t.size, length - pos)
            System.arraycopy(t, 0, okm, pos, copy)
            pos += copy
            counter++
        }
        return okm
    }

    fun sha256(data: ByteArray): ByteArray = MessageDigest.getInstance("SHA-256").digest(data)

    fun sha256Hex(data: ByteArray): String = toHex(sha256(data))

    fun toHex(bytes: ByteArray): String = buildString(bytes.size * 2) {
        val digits = "0123456789abcdef"
        for (b in bytes) {
            val v = b.toInt() and 0xFF
            append(digits[v ushr 4])
            append(digits[v and 0x0F])
        }
    }

    fun buildNonce(prefix4: ByteArray, seq: Long): ByteArray {
        val nonce = ByteArray(12)
        System.arraycopy(prefix4, 0, nonce, 0, 4)
        ByteBuffer.wrap(nonce, 4, 8).putLong(seq)
        return nonce
    }

    fun constantTimeEquals(a: ByteArray, b: ByteArray): Boolean = MessageDigest.isEqual(a, b)

    class AesGcmCipher(keyBytes: ByteArray) {
        private val secretKey = SecretKeySpec(keyBytes, "AES")
        private val cipher = Cipher.getInstance("AES/GCM/NoPadding")

        fun encrypt(nonce: ByteArray, plaintext: ByteArray, aad: ByteArray): ByteArray {
            cipher.init(Cipher.ENCRYPT_MODE, secretKey, GCMParameterSpec(128, nonce))
            cipher.updateAAD(aad)
            return cipher.doFinal(plaintext)
        }

        fun encryptInto(
            nonce: ByteArray,
            aad: ByteArray,
            plainBuf: ByteArray,
            plainOff: Int,
            plainLen: Int,
            outBuf: ByteArray,
            outOff: Int
        ): Int {
            cipher.init(Cipher.ENCRYPT_MODE, secretKey, GCMParameterSpec(128, nonce))
            cipher.updateAAD(aad)
            return cipher.doFinal(plainBuf, plainOff, plainLen, outBuf, outOff)
        }

        fun decrypt(nonce: ByteArray, ciphertextAndTag: ByteArray, aad: ByteArray): ByteArray {
            cipher.init(Cipher.DECRYPT_MODE, secretKey, GCMParameterSpec(128, nonce))
            cipher.updateAAD(aad)
            return cipher.doFinal(ciphertextAndTag)
        }
    }

    private fun copyFixed32(value: BigInteger, dest: ByteArray, offset: Int) {
        val raw = value.toByteArray()
        val srcStart = if (raw.size > 32) raw.size - 32 else 0
        val copyLen = minOf(raw.size, 32)
        System.arraycopy(raw, srcStart, dest, offset + (32 - copyLen), copyLen)
    }

    private fun derToRaw64(der: ByteArray): ByteArray {
        val out = ByteArray(64)
        var idx = 0
        require(der[idx++] == 0x30.toByte()) { "Invalid DER seq" }
        var seqLen = der[idx++].toInt() and 0xFF
        if ((seqLen and 0x80) != 0) idx += (seqLen and 0x7F)
        require(der[idx++] == 0x02.toByte()) { "Invalid DER int R" }
        val rLen = der[idx++].toInt() and 0xFF
        copyIntTo32(der, idx, rLen, out, 0)
        idx += rLen
        require(der[idx++] == 0x02.toByte()) { "Invalid DER int S" }
        val sLen = der[idx++].toInt() and 0xFF
        copyIntTo32(der, idx, sLen, out, 32)
        return out
    }

    private fun copyIntTo32(src: ByteArray, srcOff: Int, len: Int, dst: ByteArray, dstOff: Int) {
        var off = srcOff
        var l = len
        while (l > 32 && src[off] == 0.toByte()) {
            off++
            l--
        }
        val copyLen = minOf(l, 32)
        System.arraycopy(src, off + (l - copyLen), dst, dstOff + (32 - copyLen), copyLen)
    }

    private fun raw64ToDer(raw: ByteArray): ByteArray {
        val r = encodeDerInt(raw.copyOfRange(0, 32))
        val s = encodeDerInt(raw.copyOfRange(32, 64))
        val total = r.size + s.size
        val out = ByteArray(2 + total)
        out[0] = 0x30
        out[1] = total.toByte()
        System.arraycopy(r, 0, out, 2, r.size)
        System.arraycopy(s, 0, out, 2 + r.size, s.size)
        return out
    }

    private fun encodeDerInt(bytes: ByteArray): ByteArray {
        var start = 0
        while (start < bytes.size - 1 && bytes[start] == 0.toByte()) start++
        val needPad = (bytes[start].toInt() and 0x80) != 0
        val len = (bytes.size - start) + if (needPad) 1 else 0
        val out = ByteArray(2 + len)
        out[0] = 0x02
        out[1] = len.toByte()
        val dst = if (needPad) 3 else 2
        System.arraycopy(bytes, start, out, dst, bytes.size - start)
        return out
    }
}
