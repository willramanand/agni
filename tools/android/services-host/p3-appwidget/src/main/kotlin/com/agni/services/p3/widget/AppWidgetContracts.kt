package com.agni.services.p3.widget

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

/**
 * Activity-independent, renderer-independent AppWidget snapshot DTO.
 */
data class WidgetSnapshot(
    val schemaVersion: Int = SCHEMA_VERSION,
    val widgetId: Int,
    val widthDp: Int,
    val heightDp: Int,
    val updatedAtEpochMs: Long,
    val staleAfterMs: Long,
    val title: String,
    val summary: String,
) {
    fun isStale(nowEpochMs: Long): Boolean =
        nowEpochMs >= updatedAtEpochMs && (nowEpochMs - updatedAtEpochMs) > staleAfterMs

    companion object {
        const val SCHEMA_VERSION = 1
        const val MAX_SUMMARY_BYTES = 512
    }
}

interface P3AppWidgetBackend : HostServiceBackend {
    fun putSnapshot(snapshot: WidgetSnapshot): ServiceStatus
    fun getSnapshot(widgetId: Int): WidgetSnapshot?
    fun resize(widgetId: Int, widthDp: Int, heightDp: Int): ServiceStatus
    fun remove(widgetId: Int): Boolean
}

class FakeAppWidgetBackend : P3AppWidgetBackend {
    override val serviceId = ServiceId.P3_APPWIDGET
    private val store = mutableMapOf<Int, WidgetSnapshot>()

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun putSnapshot(snapshot: WidgetSnapshot): ServiceStatus {
        if (snapshot.schemaVersion != WidgetSnapshot.SCHEMA_VERSION || snapshot.widgetId <= 0) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        if (snapshot.summary.toByteArray(Charsets.UTF_8).size > WidgetSnapshot.MAX_SUMMARY_BYTES) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED)
        }
        store[snapshot.widgetId] = snapshot
        return ServiceStatus.OK
    }

    override fun getSnapshot(widgetId: Int): WidgetSnapshot? = store[widgetId]

    override fun resize(widgetId: Int, widthDp: Int, heightDp: Int): ServiceStatus {
        if (widthDp <= 0 || heightDp <= 0) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        val cur = store[widgetId] ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        store[widgetId] = cur.copy(widthDp = widthDp, heightDp = heightDp)
        return ServiceStatus.OK
    }

    override fun remove(widgetId: Int): Boolean = store.remove(widgetId) != null

    override fun close() = Unit
}
