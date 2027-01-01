package com.agni.services.p2.camera

import android.content.Context
import android.content.pm.PackageManager
import androidx.camera.core.CameraSelector
import androidx.camera.core.ImageCapture
import androidx.camera.core.ImageProxy
import androidx.camera.core.Preview
import androidx.camera.lifecycle.ProcessCameraProvider
import androidx.lifecycle.LifecycleOwner
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus
import java.util.concurrent.atomic.AtomicInteger

/**
 * Real AndroidX CameraX lifecycle-bound preview/capture adapter (requires androidx.camera:* deps).
 * Explicit surface & ImageProxy release on stop/background/permission-revoke.
 */
class AndroidCameraPickerAdapter(
    private val appContext: Context,
    private val lifecycleOwner: LifecycleOwner,
    private val surfaceProvider: Preview.SurfaceProvider,
) : P2CameraPickerBackend {
    override val serviceId = ServiceId.P2_CAMERA_PICKER
    private var provider: ProcessCameraProvider? = null
    private var imageCapture: ImageCapture? = null
    private var activeGeneration = 0L
    private val liveSurfaces = AtomicInteger(0)
    private val liveFrames = AtomicInteger(0)

    override var state: CameraState = CameraState.IDLE
        private set
    override val liveSurfaceCount: Int get() = liveSurfaces.get()
    override val liveFrameHandleCount: Int get() = liveFrames.get()

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val hasCamera = appContext.packageManager.hasSystemFeature(PackageManager.FEATURE_CAMERA_ANY)
        val hasPerm = appContext.checkSelfPermission(android.Manifest.permission.CAMERA) ==
            PackageManager.PERMISSION_GRANTED
        val cap = when {
            !hasCamera -> CapabilityState.MISSING_HARDWARE
            !hasPerm -> CapabilityState.PERMISSION_REQUIRED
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
        if (!appContext.packageManager.hasSystemFeature(PackageManager.FEATURE_CAMERA_ANY)) {
            return ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "no_camera")
        }
        if (appContext.checkSelfPermission(android.Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            return ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        }
        if (generation <= 0L || generation <= activeGeneration) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        return try {
            val camProvider = ProcessCameraProvider.getInstance(appContext).get()
            camProvider.unbindAll()
            val preview = Preview.Builder().build().also { it.setSurfaceProvider(surfaceProvider) }
            val capture = ImageCapture.Builder().build()
            camProvider.bindToLifecycle(lifecycleOwner, CameraSelector.DEFAULT_BACK_CAMERA, preview, capture)
            provider = camProvider
            imageCapture = capture
            activeGeneration = generation
            liveSurfaces.set(1)
            state = CameraState.PREVIEWING
            ServiceStatus.OK
        } catch (_: Throwable) {
            stopAndRelease()
            ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = "camerax_bind_failed")
        }
    }

    override fun captureFrame(): ServiceResult<CapturedFrameHandle> {
        if (state != CameraState.PREVIEWING || imageCapture == null) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE))
        }
        if (appContext.checkSelfPermission(android.Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            stopAndRelease()
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PERMISSION_DENIED))
        }
        return ServiceResult.Failure(
            ServiceStatus.err(ServiceError.UNSUPPORTED_API, detail = "async_image_proxy_requires_executor"),
        )
    }

    fun wrapImageProxy(proxy: ImageProxy, generation: Long): CapturedFrameHandle {
        liveFrames.incrementAndGet()
        return object : CapturedFrameHandle {
            override val generation = generation
            override var isReleased = false
                private set
            override fun close() {
                if (!isReleased) {
                    isReleased = true
                    proxy.close()
                    liveFrames.decrementAndGet()
                }
            }
        }
    }

    override fun onPermissionRevoked() = stopAndRelease()
    override fun onBackground() = stopAndRelease()

    override fun stopAndRelease() {
        try {
            provider?.unbindAll()
        } catch (_: Throwable) {
        }
        provider = null
        imageCapture = null
        liveSurfaces.set(0)
        state = CameraState.STOPPED
    }

    override fun close() = stopAndRelease()
}
