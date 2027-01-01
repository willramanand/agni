package com.agni.services.p2.location

import android.annotation.SuppressLint
import android.content.Context
import android.content.pm.PackageManager
import android.location.Location
import android.location.LocationListener
import android.location.LocationManager
import android.os.Bundle
import android.os.Looper
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

class AndroidLocationAdapter(private val appContext: Context) : P2LocationBackend {
    override val serviceId = ServiceId.P2_LOCATION
    private val lm: LocationManager?
        get() = appContext.getSystemService(Context.LOCATION_SERVICE) as? LocationManager
    private var currentListener: LocationListener? = null
    override var active: Boolean = false
        private set

    private fun grantedPrecision(): LocationPrecision = when {
        appContext.checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION) ==
            PackageManager.PERMISSION_GRANTED -> LocationPrecision.PRECISE
        appContext.checkSelfPermission(android.Manifest.permission.ACCESS_COARSE_LOCATION) ==
            PackageManager.PERMISSION_GRANTED -> LocationPrecision.APPROXIMATE
        else -> LocationPrecision.NONE
    }

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val mgr = lm ?: return ServiceCapability(serviceId, CapabilityState.MISSING_HARDWARE, minApi = 28)
        val hasAny = mgr.allProviders.isNotEmpty()
        val granted = grantedPrecision()
        val cap = when {
            !hasAny -> CapabilityState.MISSING_HARDWARE
            granted == LocationPrecision.NONE -> CapabilityState.PERMISSION_REQUIRED
            else -> CapabilityState.AVAILABLE
        }
        return ServiceCapability(serviceId, cap, minApi = 28)
    }

    override fun effectivePrecision(requested: LocationPrecision): LocationPrecision {
        val g = grantedPrecision()
        return when {
            g == LocationPrecision.NONE -> LocationPrecision.NONE
            requested == LocationPrecision.PRECISE && g == LocationPrecision.APPROXIMATE -> LocationPrecision.APPROXIMATE
            else -> requested
        }
    }

    @SuppressLint("MissingPermission")
    override fun startForegroundUpdates(requested: LocationPrecision, listener: (LocationFix) -> Unit): ServiceStatus {
        val mgr = lm ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        val eff = effectivePrecision(requested)
        if (eff == LocationPrecision.NONE) return ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        val provider = if (eff == LocationPrecision.PRECISE && mgr.isProviderEnabled(LocationManager.GPS_PROVIDER)) {
            LocationManager.GPS_PROVIDER
        } else if (mgr.isProviderEnabled(LocationManager.NETWORK_PROVIDER)) {
            LocationManager.NETWORK_PROVIDER
        } else {
            return ServiceStatus.err(ServiceError.SETTINGS_REQUIRED)
        }
        stopUpdates()
        val ll = object : LocationListener {
            override fun onLocationChanged(loc: Location) {
                listener(LocationFix(loc.latitude, loc.longitude, loc.accuracy, eff, loc.elapsedRealtimeNanos))
            }

            @Deprecated("API < 29")
            override fun onStatusChanged(provider: String?, status: Int, extras: Bundle?) = Unit
            override fun onProviderEnabled(provider: String) = Unit
            override fun onProviderDisabled(provider: String) = Unit
        }
        return try {
            mgr.requestLocationUpdates(provider, 1000L, 10f, ll, Looper.getMainLooper())
            currentListener = ll
            active = true
            ServiceStatus.OK
        } catch (_: SecurityException) {
            ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        }
    }

    override fun onBackground() = stopUpdates()

    override fun stopUpdates() {
        val ll = currentListener ?: return
        currentListener = null
        active = false
        try { lm?.removeUpdates(ll) } catch (_: Throwable) {}
    }

    override fun close() = stopUpdates()
}
