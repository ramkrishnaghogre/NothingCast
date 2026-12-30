package com.nothingcast.app.net

import android.content.Context
import android.util.Base64
import org.json.JSONArray
import org.json.JSONObject

data class PairedLaptop(
    val fingerprint: String,
    val name: String,
    val hostId: String,
    val lastHost: String,
    val lastPort: Int,
    val pubKeyPointBase64: String,
    val pairedAtMs: Long
) {
    val pubKeyPoint: ByteArray get() = Base64.decode(pubKeyPointBase64, Base64.NO_WRAP)
    val shortFingerprint: String get() = fingerprint.take(12).uppercase().chunked(4).joinToString(" ")
}

class TrustStore(context: Context) {
    private val prefs = context.getSharedPreferences("nothingcast_trust", Context.MODE_PRIVATE)

    @Synchronized
    fun getAll(): List<PairedLaptop> {
        val raw = prefs.getString(KEY_PAIRED, "[]") ?: "[]"
        val arr = JSONArray(raw)
        val out = ArrayList<PairedLaptop>(arr.length())
        for (i in 0 until arr.length()) {
            val o = arr.getJSONObject(i)
            out.add(
                PairedLaptop(
                    fingerprint = o.getString("fp"),
                    name = o.optString("name", "Windows PC"),
                    hostId = o.optString("hostId", ""),
                    lastHost = o.optString("lastHost", ""),
                    lastPort = o.optInt("lastPort", Protocol.DEFAULT_TCP_PORT),
                    pubKeyPointBase64 = o.getString("pub"),
                    pairedAtMs = o.optLong("pairedAt", 0L)
                )
            )
        }
        return out
    }

    @Synchronized
    fun findByFingerprintPrefix(fpPrefix: String): PairedLaptop? {
        if (fpPrefix.isBlank()) return null
        val p = fpPrefix.lowercase()
        return getAll().firstOrNull { it.fingerprint.lowercase().startsWith(p) }
    }

    @Synchronized
    fun save(laptop: PairedLaptop) {
        val current = getAll().filterNot { it.fingerprint == laptop.fingerprint }.toMutableList()
        current.add(0, laptop)
        persist(current)
    }

    @Synchronized
    fun updateEndpoint(fingerprint: String, host: String, port: Int, name: String? = null) {
        val updated = getAll().map {
            if (it.fingerprint == fingerprint) {
                it.copy(lastHost = host, lastPort = port, name = name ?: it.name)
            } else it
        }
        persist(updated)
    }

    @Synchronized
    fun remove(fingerprint: String) {
        persist(getAll().filterNot { it.fingerprint == fingerprint })
    }

    private fun persist(list: List<PairedLaptop>) {
        val arr = JSONArray()
        for (p in list) {
            arr.put(
                JSONObject().apply {
                    put("fp", p.fingerprint)
                    put("name", p.name)
                    put("hostId", p.hostId)
                    put("lastHost", p.lastHost)
                    put("lastPort", p.lastPort)
                    put("pub", p.pubKeyPointBase64)
                    put("pairedAt", p.pairedAtMs)
                }
            )
        }
        prefs.edit().putString(KEY_PAIRED, arr.toString()).apply()
    }

    companion object {
        private const val KEY_PAIRED = "paired_laptops"
    }
}
