package com.agni.services.p4.media

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

enum class PlaybackState(val code: Int) { IDLE(0), PLAYING(1), PAUSED(2), DUCKED(3), STOPPED(4) }
enum class AudioFocusChange(val code: Int) {
    GAIN(0), LOSS_PERMANENT(1), LOSS_TRANSIENT(2), LOSS_TRANSIENT_CAN_DUCK(3)
}
enum class AudioRoute(val code: Int) { SPEAKER(0), WIRED_HEADSET(1), BLUETOOTH(2) }

interface P4MediaBackend : HostServiceBackend {
    val playbackState: PlaybackState
    val volumePercent: Int
    val route: AudioRoute
    fun play(): ServiceStatus
    fun pause()
    fun onAudioFocusChange(change: AudioFocusChange)
    fun onRouteChanged(newRoute: AudioRoute, becameNoisy: Boolean)
}

class FakeMediaBackend(var focusAvailable: Boolean = true) : P4MediaBackend {
    override val serviceId = ServiceId.P4_MEDIA
    override var playbackState: PlaybackState = PlaybackState.IDLE
        private set
    override var volumePercent: Int = 100
        private set
    override var route: AudioRoute = AudioRoute.SPEAKER
        private set
    private var resumeOnGain = false
    private var released = false

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun play(): ServiceStatus {
        if (released) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        if (!focusAvailable) return ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "audio_focus_denied")
        playbackState = PlaybackState.PLAYING
        volumePercent = 100
        resumeOnGain = false
        return ServiceStatus.OK
    }

    override fun pause() {
        if (playbackState == PlaybackState.PLAYING || playbackState == PlaybackState.DUCKED) {
            playbackState = PlaybackState.PAUSED
            resumeOnGain = false
        }
    }

    override fun onAudioFocusChange(change: AudioFocusChange) {
        if (released) return
        when (change) {
            AudioFocusChange.GAIN -> {
                volumePercent = 100
                if (playbackState == PlaybackState.DUCKED || resumeOnGain) {
                    playbackState = PlaybackState.PLAYING
                    resumeOnGain = false
                }
            }
            AudioFocusChange.LOSS_PERMANENT -> {
                resumeOnGain = false
                playbackState = PlaybackState.STOPPED
            }
            AudioFocusChange.LOSS_TRANSIENT -> {
                if (playbackState == PlaybackState.PLAYING) {
                    resumeOnGain = true
                    playbackState = PlaybackState.PAUSED
                }
            }
            AudioFocusChange.LOSS_TRANSIENT_CAN_DUCK -> {
                if (playbackState == PlaybackState.PLAYING) {
                    volumePercent = 25
                    playbackState = PlaybackState.DUCKED
                }
            }
        }
    }

    override fun onRouteChanged(newRoute: AudioRoute, becameNoisy: Boolean) {
        route = newRoute
        if (becameNoisy && (playbackState == PlaybackState.PLAYING || playbackState == PlaybackState.DUCKED)) {
            playbackState = PlaybackState.PAUSED
            resumeOnGain = false
        }
    }

    override fun close() {
        released = true
        resumeOnGain = false
        playbackState = PlaybackState.STOPPED
    }
}
