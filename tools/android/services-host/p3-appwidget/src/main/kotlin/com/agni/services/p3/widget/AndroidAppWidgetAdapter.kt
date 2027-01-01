package com.agni.services.p3.widget

import android.appwidget.AppWidgetManager
import android.appwidget.AppWidgetProvider
import android.content.Context
import android.os.Bundle
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

/**
 * Activity-independent AppWidget snapshot store using SharedPreferences only
 * (zero Activity, zero native renderer, zero GPU dependency).
 */
class AndroidAppWidgetAdapter(private val appContext: Context) : P3AppWidgetBackend {
    override val serviceId = ServiceId.P3_APPWIDGET
    private val prefs get() = appContext.getSharedPreferences("agni_widget_snapshots", Context.MODE_PRIVATE)

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun putSnapshot(snapshot: WidgetSnapshot): ServiceStatus {
        if (snapshot.schemaVersion != WidgetSnapshot.SCHEMA_VERSION || snapshot.widgetId <= 0) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        if (snapshot.summary.toByteArray(Charsets.UTF_8).size > WidgetSnapshot.MAX_SUMMARY_BYTES) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED)
        }
        val p = "w${snapshot.widgetId}_"
        prefs.edit()
            .putInt("${p}schema", snapshot.schemaVersion)
            .putInt("${p}w", snapshot.widthDp)
            .putInt("${p}h", snapshot.heightDp)
            .putLong("${p}ts", snapshot.updatedAtEpochMs)
            .putLong("${p}stale", snapshot.staleAfterMs)
            .putString("${p}title", snapshot.title)
            .putString("${p}summary", snapshot.summary)
            .apply()
        return ServiceStatus.OK
    }

    override fun getSnapshot(widgetId: Int): WidgetSnapshot? {
        val p = "w${widgetId}_"
        if (!prefs.contains("${p}schema")) return null
        return WidgetSnapshot(
            schemaVersion = prefs.getInt("${p}schema", 0),
            widgetId = widgetId,
            widthDp = prefs.getInt("${p}w", 0),
            heightDp = prefs.getInt("${p}h", 0),
            updatedAtEpochMs = prefs.getLong("${p}ts", 0L),
            staleAfterMs = prefs.getLong("${p}stale", 0L),
            title = prefs.getString("${p}title", "") ?: "",
            summary = prefs.getString("${p}summary", "") ?: "",
        )
    }

    override fun resize(widgetId: Int, widthDp: Int, heightDp: Int): ServiceStatus {
        if (widthDp <= 0 || heightDp <= 0) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        val existing = getSnapshot(widgetId) ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        return putSnapshot(existing.copy(widthDp = widthDp, heightDp = heightDp))
    }

    override fun remove(widgetId: Int): Boolean {
        val p = "w${widgetId}_"
        if (!prefs.contains("${p}schema")) return false
        prefs.edit()
            .remove("${p}schema").remove("${p}w").remove("${p}h")
            .remove("${p}ts").remove("${p}stale").remove("${p}title").remove("${p}summary")
            .apply()
        return true
    }

    override fun close() = Unit
}

class AgniSnapshotAppWidgetProvider : AppWidgetProvider() {
    override fun onAppWidgetOptionsChanged(
        context: Context,
        appWidgetManager: AppWidgetManager,
        appWidgetId: Int,
        newOptions: Bundle,
    ) {
        val width = newOptions.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH, 0)
        val height = newOptions.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_HEIGHT, 0)
        if (width > 0 && height > 0) {
            AndroidAppWidgetAdapter(context.applicationContext).resize(appWidgetId, width, height)
        }
    }

    override fun onDeleted(context: Context, appWidgetIds: IntArray) {
        val adapter = AndroidAppWidgetAdapter(context.applicationContext)
        appWidgetIds.forEach { adapter.remove(it) }
    }
}
