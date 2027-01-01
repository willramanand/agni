package com.agni.services.p2.biometrics

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

enum class BiometricHardwareStatus(val code: Int) {
    READY(0), MISSING_HARDWARE(1), HARDWARE_UNAVAILABLE(2), NOT_ENROLLED(3), LOCKED_OUT(4)
}

interface P2BiometricsBackend : HostServiceBackend {
    val promptActive: Boolean
    fun beginPrompt(isForeground: Boolean, title: String, callback: (ServiceStatus) -> Unit): ServiceStatus
    fun cancelPrompt()
}

class FakeBiometricsBackend(
    var hardwareStatus: BiometricHardwareStatus = BiometricHardwareStatus.READY,
) : P2BiometricsBackend {
    override val serviceId = ServiceId.P2_BIOMETRICS
    override var promptActive: Boolean = false
        private set
    private var callback: ((ServiceStatus) -> Unit)? = null
    var successCount = 0
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val state = when (hardwareStatus) {
            BiometricHardwareStatus.READY -> CapabilityState.AVAILABLE
            BiometricHardwareStatus.MISSING_HARDWARE -> CapabilityState.MISSING_HARDWARE
            BiometricHardwareStatus.HARDWARE_UNAVAILABLE -> CapabilityState.UNAVAILABLE
            BiometricHardwareStatus.NOT_ENROLLED -> CapabilityState.SETTINGS_REQUIRED
            BiometricHardwareStatus.LOCKED_OUT -> CapabilityState.UNAVAILABLE
        }
        return ServiceCapability(serviceId, state, minApi = 28)
    }

    override fun beginPrompt(isForeground: Boolean, title: String, callback: (ServiceStatus) -> Unit): ServiceStatus {
        if (!isForeground) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        if (title.isBlank()) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (promptActive) return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED)
        return when (hardwareStatus) {
            BiometricHardwareStatus.READY -> {
                promptActive = true
                this.callback = callback
                ServiceStatus.OK
            }
            BiometricHardwareStatus.MISSING_HARDWARE,
            BiometricHardwareStatus.HARDWARE_UNAVAILABLE,
            -> ServiceStatus.err(ServiceError.UNAVAILABLE)
            BiometricHardwareStatus.NOT_ENROLLED -> ServiceStatus.err(ServiceError.SETTINGS_REQUIRED)
            BiometricHardwareStatus.LOCKED_OUT -> ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED)
        }
    }

    fun completeForTest(status: ServiceStatus) {
        if (!promptActive) return
        val cb = callback
        promptActive = false
        callback = null
        if (status.isOk) successCount++
        cb?.invoke(status)
    }

    override fun cancelPrompt() {
        completeForTest(ServiceStatus.err(ServiceError.USER_CANCELLED))
    }

    override fun close() {
        if (promptActive) {
            completeForTest(ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED))
        }
    }
}
