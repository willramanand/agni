package com.agni.services.p4.media

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

class AndroidMediaAdapter(private val appContext: Context) : P4MediaBackend {
    override val serviceId = ServiceId.P4_MEDIA
    private val am: AudioManager?
        get() = appContext.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
    private var focusRequest: AudioFocusRequest? = null
    private var noisyReceiverRegistered = false
    private var resumeOnGain = false
    private var released = false

    override var playbackState: PlaybackState = PlaybackState.IDLE
        private set
    override var volumePercent: Int = 100
        private set
    override var route: AudioRoute = AudioRoute.SPEAKER
        private set

    private val noisyReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent?.action == AudioManager.ACTION_AUDIO_BECOMING_NOISY) {
                onRouteChanged(AudioRoute.SPEAKER, becameNoisy = true)
            }
        }
    }

    private val focusListener = AudioManager.OnAudioFocusChangeListener { change ->
        val mapped = when (change) {
            AudioManager.AUDIOFOCUS_GAIN -> AudioFocusChange.GAIN
            AudioManager.AUDIOFOCUS_LOSS -> AudioFocusChange.LOSS_PERMANENT
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> AudioFocusChange.LOSS_TRANSIENT
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> AudioFocusChange.LOSS_TRANSIENT_CAN_DUCK
            else -> return@OnAudioFocusChangeListener
        }
        onAudioFocusChange(mapped)
    }

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(
            serviceId,
            if (am != null) CapabilityState.AVAILABLE else CapabilityState.UNAVAILABLE,
            minApi = 28,
        )

    override fun play(): ServiceStatus {
        if (released) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        val mgr = am ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        val attrs = AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
            .build()
        val req = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
            .setAudioAttributes(attrs)
            .setOnAudioFocusChangeListener(focusListener)
            .build()
        if (mgr.requestAudioFocus(req) != AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            return ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "audio_focus_denied")
        }
        focusRequest = req
        if (!noisyReceiverRegistered) {
            appContext.registerReceiver(noisyReceiver, IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY))
            noisyReceiverRegistered = true
        }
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
                abandonFocus()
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

    private fun abandonFocus() {
        focusRequest?.let { am?.abandonAudioFocusRequest(it) }
        focusRequest = null
    }

    override fun close() {
        if (released) return
        released = true
        abandonFocus()
        if (noisyReceiverRegistered) {
            try { appContext.unregisterReceiver(noisyReceiver) } catch (_: Throwable) {}
            noisyReceiverRegistered = false
        }
        playbackState = PlaybackState.STOPPED
    }
}
