package com.nothingcast.app.ui

import android.content.Context
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

enum class ResolutionPreset(val label: String, val maxLongEdge: Int) {
    NATIVE("Native", 2412),
    FHD("1080p", 1920),
    HD("720p", 1280)
}

enum class AudioCodecOption(val id: String, val label: String) {
    PCM("pcm", "PCM Lossless (Best sync & quality)"),
    OPUS("opus", "Opus (Low bandwidth)")
}

data class CastSettings(
    val resolution: ResolutionPreset = ResolutionPreset.FHD,
    val fps: Int = 60,
    val bitrateMbps: Int = 8,
    val bufferMs: Int = 1500,
    val includeAudio: Boolean = true,
    val audioCodec: AudioCodecOption = AudioCodecOption.PCM
) {
    companion object {
        private const val PREFS = "nothingcast_settings"
        fun load(ctx: Context): CastSettings {
            val p = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            val resName = p.getString("resolution", ResolutionPreset.FHD.name) ?: ResolutionPreset.FHD.name
            val audioName = p.getString("audioCodec", AudioCodecOption.PCM.name) ?: AudioCodecOption.PCM.name
            return CastSettings(
                resolution = runCatching { ResolutionPreset.valueOf(resName) }.getOrDefault(ResolutionPreset.FHD),
                fps = p.getInt("fps", 60),
                bitrateMbps = p.getInt("bitrateMbps", 8).coerceIn(3, 20),
                bufferMs = p.getInt("bufferMs", 1500).coerceIn(400, 2500),
                includeAudio = p.getBoolean("includeAudio", true),
                audioCodec = runCatching { AudioCodecOption.valueOf(audioName) }.getOrDefault(AudioCodecOption.PCM)
            )
        }

        fun save(ctx: Context, s: CastSettings) {
            ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putString("resolution", s.resolution.name)
                .putInt("fps", s.fps)
                .putInt("bitrateMbps", s.bitrateMbps)
                .putInt("bufferMs", s.bufferMs)
                .putBoolean("includeAudio", s.includeAudio)
                .putString("audioCodec", s.audioCodec.name)
                .apply()
        }
    }
}

sealed class ProjectionStatus {
    data object Idle : ProjectionStatus()
    data class Connecting(val targetName: String) : ProjectionStatus()
    data class Casting(
        val targetName: String,
        val targetHost: String,
        val fingerprintShort: String,
        val width: Int,
        val height: Int,
        val fps: Int,
        val bitrateKbps: Int,
        val rttMs: Int,
        val audioActive: Boolean,
        val audioCodec: String
    ) : ProjectionStatus()
    data class Error(val message: String, val needsPairing: Boolean = false) : ProjectionStatus()
}

object CastState {
    private val _status = MutableStateFlow<ProjectionStatus>(ProjectionStatus.Idle)
    val status: StateFlow<ProjectionStatus> = _status.asStateFlow()

    fun update(newStatus: ProjectionStatus) {
        _status.value = newStatus
    }
}
