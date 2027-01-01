package com.agni.services.p2.sensors

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

data class SensorSample(val sensorType: Int, val timestampNs: Long, val values: FloatArray) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is SensorSample) return false
        return sensorType == other.sensorType && timestampNs == other.timestampNs && values.contentEquals(other.values)
    }

    override fun hashCode(): Int = 31 * (31 * sensorType + timestampNs.hashCode()) + values.contentHashCode()
}

interface P2SensorsBackend : HostServiceBackend {
    val activeCount: Int
    fun subscribe(sensorType: Int, requestedPeriodUs: Int, listener: (SensorSample) -> Unit): ServiceStatus
    fun onBackground()
    fun onForeground()
    fun unsubscribeAll()
}

class FakeSensorsBackend : P2SensorsBackend {
    override val serviceId = ServiceId.P2_SENSORS
    private data class Sub(val periodUs: Int, var lastNs: Long, val listener: (SensorSample) -> Unit, var delivered: Int = 0, var dropped: Int = 0)
    private val subs = mutableMapOf<Int, Sub>()
    private var isForeground = true
    override val activeCount: Int get() = subs.size
    var unsubscribedOnBgCount = 0
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun subscribe(sensorType: Int, requestedPeriodUs: Int, listener: (SensorSample) -> Unit): ServiceStatus {
        if (!isForeground) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        if (sensorType <= 0) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (subs.size >= MAX_SUBSCRIPTIONS && sensorType !in subs) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED)
        }
        val clamped = requestedPeriodUs.coerceAtLeast(MIN_SAMPLE_PERIOD_US)
        subs[sensorType] = Sub(clamped, 0L, listener)
        return ServiceStatus.OK
    }

    fun emitForTest(sample: SensorSample): Boolean {
        if (!isForeground) return false
        val sub = subs[sample.sensorType] ?: return false
        val minDeltaNs = sub.periodUs.toLong() * 1000L
        if (sub.delivered > 0 && sample.timestampNs < sub.lastNs + minDeltaNs) {
            sub.dropped++
            return false
        }
        sub.lastNs = sample.timestampNs
        sub.delivered++
        sub.listener(sample)
        return true
    }

    override fun onBackground() {
        isForeground = false
        unsubscribedOnBgCount += subs.size
        subs.clear()
    }

    override fun onForeground() {
        isForeground = true
    }

    override fun unsubscribeAll() {
        subs.clear()
    }

    override fun close() = unsubscribeAll()

    companion object {
        const val MIN_SAMPLE_PERIOD_US = 20_000 // 50 Hz ceiling
        const val MAX_SUBSCRIPTIONS = 8
    }
}
