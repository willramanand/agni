package com.agni.services.p2.camera

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus
import java.io.Closeable

enum class MediaPickerFilter(val code: Int) { IMAGE(0), VIDEO(1), IMAGE_AND_VIDEO(2) }
enum class CameraState(val code: Int) { IDLE(0), PREVIEWING(1), STOPPED(2) }

data class PickerSelection(
    val uri: String,
    val mimeType: String,
)

interface CapturedFrameHandle : Closeable {
    val generation: Long
    val isReleased: Boolean
    override fun close()
}

interface P2CameraPickerBackend : HostServiceBackend {
    val state: CameraState
    val liveSurfaceCount: Int
    val liveFrameHandleCount: Int
    fun validatePickerResult(filter: MediaPickerFilter, cancelled: Boolean, uri: String?, mimeType: String?): ServiceResult<PickerSelection>
    fun startPreview(generation: Long): ServiceStatus
    fun captureFrame(): ServiceResult<CapturedFrameHandle>
    fun onPermissionRevoked()
    fun onBackground()
    fun stopAndRelease()
}

class FakeCameraPickerBackend(
    var hasCameraHardware: Boolean = true,
    var permissionGranted: Boolean = true,
    var isForeground: Boolean = true,
) : P2CameraPickerBackend {
    override val serviceId = ServiceId.P2_CAMERA_PICKER
    override var state: CameraState = CameraState.IDLE
        private set
    private var activeGeneration = 0L
    override var liveSurfaceCount = 0
        private set
    private var liveFrames = 0
    override val liveFrameHandleCount: Int get() = liveFrames
    var releasedSurfaceCount = 0
        private set
    var releasedFrameCount = 0
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val cap = when {
            !hasCameraHardware -> CapabilityState.MISSING_HARDWARE
            !permissionGranted -> CapabilityState.PERMISSION_REQUIRED
            else -> CapabilityState.AVAILABLE
        }
        return ServiceCapability(serviceId, cap, minApi = 28)
    }

    override fun validatePickerResult(
        filter: MediaPickerFilter,
        cancelled: Boolean,
        uri: String?,
        mimeType: String?,
    ): ServiceResult<PickerSelection> {
        if (cancelled) return ServiceResult.Failure(ServiceStatus.err(ServiceError.USER_CANCELLED))
        if (uri.isNullOrBlank() || !uri.startsWith("content://") || mimeType.isNullOrBlank()) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT))
        }
        return ServiceResult.Success(PickerSelection(uri, mimeType))
    }

    override fun startPreview(generation: Long): ServiceStatus {
        if (!hasCameraHardware) return ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "no_camera")
        if (!permissionGranted) return ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        if (!isForeground) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        if (generation <= 0L || generation <= activeGeneration) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "stale_generation")
        }
        if (liveSurfaceCount > 0) stopAndRelease()
        activeGeneration = generation
        liveSurfaceCount = 1
        state = CameraState.PREVIEWING
        return ServiceStatus.OK
    }

    override fun captureFrame(): ServiceResult<CapturedFrameHandle> {
        if (state != CameraState.PREVIEWING || liveSurfaceCount == 0) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE))
        }
        if (!permissionGranted) {
            stopAndRelease()
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PERMISSION_DENIED))
        }
        liveFrames++
        val gen = activeGeneration
        val handle = object : CapturedFrameHandle {
            override val generation = gen
            override var isReleased = false
                private set
            override fun close() {
                if (!isReleased) {
                    isReleased = true
                    if (liveFrames > 0) liveFrames--
                    releasedFrameCount++
                }
            }
        }
        return ServiceResult.Success(handle)
    }

    override fun onPermissionRevoked() {
        permissionGranted = false
        stopAndRelease()
    }

    override fun onBackground() {
        isForeground = false
        stopAndRelease()
    }

    override fun stopAndRelease() {
        if (liveSurfaceCount > 0) {
            liveSurfaceCount = 0
            releasedSurfaceCount++
        }
        if (liveFrames > 0) {
            releasedFrameCount += liveFrames
            liveFrames = 0
        }
        state = CameraState.STOPPED
    }

    override fun close() = stopAndRelease()
}
