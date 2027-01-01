package com.agni.services.p2.location

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

enum class LocationPrecision(val code: Int) { NONE(0), APPROXIMATE(1), PRECISE(2) }

data class LocationFix(
    val latitude: Double,
    val longitude: Double,
    val accuracyMeters: Float,
    val precision: LocationPrecision,
    val timestampNs: Long,
)

interface P2LocationBackend : HostServiceBackend {
    val active: Boolean
    fun effectivePrecision(requested: LocationPrecision): LocationPrecision
    fun startForegroundUpdates(requested: LocationPrecision, listener: (LocationFix) -> Unit): ServiceStatus
    fun onBackground()
    fun stopUpdates()
}

class FakeLocationBackend(
    var hasProvider: Boolean = true,
    var providerEnabled: Boolean = true,
    var grantedPrecision: LocationPrecision = LocationPrecision.APPROXIMATE,
    var isForeground: Boolean = true,
) : P2LocationBackend {
    override val serviceId = ServiceId.P2_LOCATION
    override var active: Boolean = false
        private set
    private var listener: ((LocationFix) -> Unit)? = null

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val state = when {
            !hasProvider -> CapabilityState.MISSING_HARDWARE
            !providerEnabled -> CapabilityState.SETTINGS_REQUIRED
            grantedPrecision == LocationPrecision.NONE -> CapabilityState.PERMISSION_REQUIRED
            else -> CapabilityState.AVAILABLE
        }
        return ServiceCapability(serviceId, state, minApi = 28)
    }

    override fun effectivePrecision(requested: LocationPrecision): LocationPrecision = when {
        grantedPrecision == LocationPrecision.NONE -> LocationPrecision.NONE
        requested == LocationPrecision.PRECISE && grantedPrecision == LocationPrecision.APPROXIMATE ->
            LocationPrecision.APPROXIMATE
        else -> requested
    }

    override fun startForegroundUpdates(requested: LocationPrecision, listener: (LocationFix) -> Unit): ServiceStatus {
        if (requested == LocationPrecision.NONE) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (!isForeground) return ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "foreground_only")
        if (!hasProvider) return ServiceStatus.err(ServiceError.UNAVAILABLE)
        if (!providerEnabled) return ServiceStatus.err(ServiceError.SETTINGS_REQUIRED)
        if (grantedPrecision == LocationPrecision.NONE) return ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        this.listener = listener
        this.active = true
        return ServiceStatus.OK
    }

    fun emitFixForTest(fix: LocationFix) {
        if (active && isForeground) listener?.invoke(fix)
    }

    override fun onBackground() {
        isForeground = false
        stopUpdates()
    }

    override fun stopUpdates() {
        active = false
        listener = null
    }

    override fun close() = stopUpdates()
}
