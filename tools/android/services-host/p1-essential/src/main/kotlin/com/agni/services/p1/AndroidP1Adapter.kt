package com.agni.services.p1

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.content.Context
import android.content.Intent
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.Uri
import android.os.Build
import com.agni.services.core.CancellationToken
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus
import java.io.Closeable
import java.io.IOException
import java.util.concurrent.atomic.AtomicInteger

/**
 * Real Android ContentResolver SAF adapter (API 28+).
 * NEVER requires physical file paths; enforces byte limit and UTF-8 validation on streams.
 */
class AndroidP1SafAdapter(private val appContext: Context) : P1SafBackend {
    override val serviceId = ServiceId.P1_SAF
    private val resolver get() = appContext.contentResolver
    private val activeGrants = linkedSetOf<String>()

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun readDocument(
        uri: String,
        maxBytes: Int,
        validateUtf8: Boolean,
        cancellation: CancellationToken?,
    ): ServiceResult<SafReadResult> {
        if (!SafValidation.isValidContentUri(uri)) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "non_content_uri"))
        }
        val parsed = Uri.parse(uri)
        val input = try {
            resolver.openInputStream(parsed)
        } catch (_: SecurityException) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PERMISSION_DENIED))
        } catch (_: IOException) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PROVIDER_FAILURE))
        } ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "null_stream"))
        return SafValidation.readBoundedStream(
            uri = uri,
            stream = input,
            streamKind = SafStreamKind.UNKNOWN_LENGTH,
            maxBytes = maxBytes,
            validateUtf8 = validateUtf8,
            cancellation = cancellation,
        )
    }

    override fun writeDocumentTransactional(uri: String, bytes: ByteArray, maxBytes: Int): ServiceStatus {
        if (!SafValidation.isValidContentUri(uri)) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "non_content_uri")
        }
        if (bytes.size > maxBytes) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, bytes.size)
        }
        return try {
            val parsed = Uri.parse(uri)
            val stream = resolver.openOutputStream(parsed, "wt")
                ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
            stream.use { out ->
                out.write(bytes)
                out.flush()
            }
            ServiceStatus.OK
        } catch (_: SecurityException) {
            ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        } catch (_: IOException) {
            ServiceStatus.err(ServiceError.PROVIDER_FAILURE)
        }
    }

    override fun takePersistableGrant(uri: String, mode: PersistableGrantMode): ServiceStatus {
        if (!SafValidation.isValidContentUri(uri)) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        val flags = (if ((mode.bits and 1) != 0) Intent.FLAG_GRANT_READ_URI_PERMISSION else 0) or
            (if ((mode.bits and 2) != 0) Intent.FLAG_GRANT_WRITE_URI_PERMISSION else 0)
        return try {
            resolver.takePersistableUriPermission(Uri.parse(uri), flags)
            activeGrants.add(uri)
            ServiceStatus.OK
        } catch (_: SecurityException) {
            ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        }
    }

    override fun releasePersistableGrant(uri: String): Boolean {
        return try {
            resolver.releasePersistableUriPermission(
                Uri.parse(uri),
                Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION,
            )
            activeGrants.remove(uri)
        } catch (_: SecurityException) {
            false
        }
    }

    override fun activePersistableGrantCount(): Int = activeGrants.size

    override fun share(request: ShareRequest): ServiceStatus {
        if (request.mimeType.isBlank()) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = request.mimeType
            if (request.subject.isNotEmpty()) putExtra(Intent.EXTRA_SUBJECT, request.subject)
            val contentUri = request.contentUri
            if (contentUri != null) {
                if (!SafValidation.isValidContentUri(contentUri)) {
                    return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "share_non_content_uri")
                }
                putExtra(Intent.EXTRA_STREAM, Uri.parse(contentUri))
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            } else if (!request.text.isNullOrEmpty()) {
                putExtra(Intent.EXTRA_TEXT, request.text)
            } else {
                return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
            }
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        val resolved = intent.resolveActivity(appContext.packageManager)
            ?: return ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "no_share_handler")
        return try {
            val chooser = Intent.createChooser(intent, null).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            appContext.startActivity(chooser)
            ServiceStatus.OK
        } catch (_: Throwable) {
            ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = resolved.packageName)
        }
    }

    override fun close() {
        activeGrants.clear()
    }
}

class AndroidP1ConnectivityAdapter(private val appContext: Context) : P1ConnectivityBackend {
    override val serviceId = ServiceId.P1_CONNECTIVITY
    private val cm: ConnectivityManager?
        get() = appContext.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
    private val generation = AtomicInteger(0)
    private val listeners = linkedSetOf<(ConnectivitySnapshot) -> Unit>()
    @Volatile private var offlineOverride = false
    @Volatile override var current: ConnectivitySnapshot = ConnectivitySnapshot.offline(0)
        private set
    private var callback: ConnectivityManager.NetworkCallback? = null

    override val effectiveOnline: Boolean
        get() = !offlineOverride && current.connected && current.validated

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(
            serviceId,
            if (cm != null) CapabilityState.AVAILABLE else CapabilityState.UNAVAILABLE,
            minApi = 28,
        )

    override fun attach(): ServiceStatus {
        val manager = cm ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        if (callback != null) return ServiceStatus.OK
        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onCapabilitiesChanged(network: Network, caps: NetworkCapabilities) {
                emit(snapshotFrom(caps))
            }

            override fun onLost(network: Network) {
                emit(ConnectivitySnapshot.offline(generation.incrementAndGet()))
            }
        }
        return try {
            manager.registerDefaultNetworkCallback(cb)
            callback = cb
            val active = manager.activeNetwork?.let { manager.getNetworkCapabilities(it) }
            emit(if (active != null) snapshotFrom(active) else ConnectivitySnapshot.offline(generation.incrementAndGet()))
            ServiceStatus.OK
        } catch (_: SecurityException) {
            ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        }
    }

    override fun detach() {
        val cb = callback ?: return
        callback = null
        try {
            cm?.unregisterNetworkCallback(cb)
        } catch (_: Throwable) {
        }
    }

    override fun setOfflineOverride(offline: Boolean) {
        offlineOverride = offline
    }

    override fun subscribe(listener: (ConnectivitySnapshot) -> Unit): Closeable {
        synchronized(listeners) { listeners.add(listener) }
        return Closeable { synchronized(listeners) { listeners.remove(listener) } }
    }

    override fun close() {
        detach()
        synchronized(listeners) { listeners.clear() }
    }

    private fun emit(snap: ConnectivitySnapshot) {
        current = snap
        val copy = synchronized(listeners) { listeners.toList() }
        copy.forEach { it(snap) }
    }

    private fun snapshotFrom(caps: NetworkCapabilities): ConnectivitySnapshot {
        val transport = when {
            caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> NetworkTransport.WIFI
            caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> NetworkTransport.CELLULAR
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> NetworkTransport.ETHERNET
            else -> NetworkTransport.OTHER
        }
        val validated = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
        val internet = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
        val metered = !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)
        return ConnectivitySnapshot(
            connected = internet,
            validated = validated,
            metered = metered,
            transport = transport,
            generation = generation.incrementAndGet(),
        )
    }
}

class AndroidP1NotificationAdapter(private val appContext: Context) : P1NotificationBackend {
    override val serviceId = ServiceId.P1_NOTIFICATIONS
    private val nextId = AtomicInteger(1)
    private val nm: NotificationManager?
        get() = appContext.getSystemService(Context.NOTIFICATION_SERVICE) as? NotificationManager

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val mgr = nm ?: return ServiceCapability(serviceId, CapabilityState.UNAVAILABLE, minApi = 28)
        val state = if (Build.VERSION.SDK_INT >= 33 && !mgr.areNotificationsEnabled()) {
            CapabilityState.PERMISSION_REQUIRED
        } else {
            CapabilityState.AVAILABLE
        }
        return ServiceCapability(serviceId, state, minApi = 28)
    }

    override fun registerChannel(spec: NotificationChannelSpec): ServiceStatus {
        val mgr = nm ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        if (spec.id.isBlank()) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        val channel = NotificationChannel(spec.id, spec.name, spec.importance)
        mgr.createNotificationChannel(channel)
        return ServiceStatus.OK
    }

    override fun post(channelId: String, title: String, body: String): ServiceStatus {
        val mgr = nm ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        if (Build.VERSION.SDK_INT >= 33 && !mgr.areNotificationsEnabled()) {
            return ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        }
        val ch = mgr.getNotificationChannel(channelId)
            ?: return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "unknown_channel")
        if (ch.importance == NotificationManager.IMPORTANCE_NONE) {
            return ServiceStatus.err(ServiceError.SETTINGS_REQUIRED, detail = "channel_disabled")
        }
        val titleBytes = title.toByteArray(Charsets.UTF_8).size
        val bodyBytes = body.toByteArray(Charsets.UTF_8).size
        if (titleBytes > 256 || bodyBytes > 2048) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, detail = "payload_too_large")
        }
        val notification = Notification.Builder(appContext, channelId)
            .setContentTitle(title)
            .setContentText(body)
            .setSmallIcon(appContext.applicationInfo.icon)
            .build()
        return try {
            mgr.notify(nextId.getAndIncrement(), notification)
            ServiceStatus.OK
        } catch (_: SecurityException) {
            ServiceStatus.err(ServiceError.PERMISSION_DENIED)
        }
    }

    override fun close() = Unit
}
