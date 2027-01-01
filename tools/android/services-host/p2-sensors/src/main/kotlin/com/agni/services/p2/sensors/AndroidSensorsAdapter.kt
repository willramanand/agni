package com.agni.services.p2.sensors

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

class AndroidSensorsAdapter(private val appContext: Context) : P2SensorsBackend {
    override val serviceId = ServiceId.P2_SENSORS
    private val sm: SensorManager?
        get() = appContext.getSystemService(Context.SENSOR_SERVICE) as? SensorManager
    private val registered = mutableMapOf<Int, SensorEventListener>()
    @Volatile private var isForeground = true
    override val activeCount: Int get() = synchronized(registered) { registered.size }

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(
            serviceId,
            if (sm != null) CapabilityState.AVAILABLE else CapabilityState.MISSING_HARDWARE,
            minApi = 28,
        )

    override fun subscribe(sensorType: Int, requestedPeriodUs: Int, listener: (SensorSample) -> Unit): ServiceStatus {
        if (!isForeground) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        val mgr = sm ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        val sensor = mgr.getDefaultSensor(sensorType) ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        val clamped = requestedPeriodUs.coerceAtLeast(FakeSensorsBackend.MIN_SAMPLE_PERIOD_US)
        val el = object : SensorEventListener {
            override fun onSensorChanged(event: SensorEvent) {
                if (isForeground) listener(SensorSample(event.sensor.type, event.timestamp, event.values.copyOf()))
            }

            override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
        }
        synchronized(registered) {
            registered.remove(sensorType)?.let { mgr.unregisterListener(it) }
            if (!mgr.registerListener(el, sensor, clamped)) {
                return ServiceStatus.err(ServiceError.PROVIDER_FAILURE)
            }
            registered[sensorType] = el
        }
        return ServiceStatus.OK
    }

    override fun onBackground() {
        isForeground = false
        unsubscribeAll()
    }

    override fun onForeground() {
        isForeground = true
    }

    override fun unsubscribeAll() {
        val mgr = sm
        val copy = synchronized(registered) {
            val vals = registered.values.toList()
            registered.clear()
            vals
        }
        if (mgr != null) {
            copy.forEach { mgr.unregisterListener(it) }
        }
    }

    override fun close() = unsubscribeAll()
}
