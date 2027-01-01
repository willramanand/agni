package com.agni.services.p1

import com.agni.services.core.CancellationToken
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus
import java.io.Closeable
import java.io.InputStream
import java.util.concurrent.atomic.AtomicInteger

class FakeP1SafBackend : P1SafBackend {
    override val serviceId = ServiceId.P1_SAF

    data class FakeDoc(val bytes: ByteArray, val streamKind: SafStreamKind, val chunkSize: Int = 7)

    private val docs = mutableMapOf<String, FakeDoc>()
    private val grants = linkedMapOf<String, Int>()
    val openedStreams = AtomicInteger(0)
    val closedStreams = AtomicInteger(0)
    var failWriteOnCommit: Boolean = false
    var shareCount: Int = 0
        private set

    fun seedDocument(
        uri: String,
        bytes: ByteArray,
        streamKind: SafStreamKind = SafStreamKind.REGULAR,
        chunkSize: Int = 7,
    ) {
        docs[uri] = FakeDoc(bytes.copyOf(), streamKind, chunkSize.coerceAtLeast(1))
    }

    fun storedBytes(uri: String): ByteArray? = docs[uri]?.bytes?.copyOf()
    val leakedStreamCount: Int get() = openedStreams.get() - closedStreams.get()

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
        val doc = docs[uri]
            ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "doc_missing"))
        openedStreams.incrementAndGet()
        val trackedStream = object : InputStream() {
            private var pos = 0
            private var closed = false
            override fun read(): Int {
                if (pos >= doc.bytes.size) return -1
                return doc.bytes[pos++].toInt() and 0xFF
            }

            override fun read(b: ByteArray, off: Int, len: Int): Int {
                if (pos >= doc.bytes.size) return -1
                // Simulate small/arbitrary chunks (e.g. split UTF-8 multibyte chars across reads).
                val take = minOf(len, doc.chunkSize, doc.bytes.size - pos)
                System.arraycopy(doc.bytes, pos, b, off, take)
                pos += take
                return take
            }

            override fun close() {
                if (!closed) {
                    closed = true
                    closedStreams.incrementAndGet()
                }
            }
        }
        return SafValidation.readBoundedStream(
            uri = uri,
            stream = trackedStream,
            streamKind = doc.streamKind,
            maxBytes = maxBytes,
            validateUtf8 = validateUtf8,
            cancellation = cancellation,
            chunkSize = doc.chunkSize,
        )
    }

    override fun writeDocumentTransactional(uri: String, bytes: ByteArray, maxBytes: Int): ServiceStatus {
        if (!SafValidation.isValidContentUri(uri)) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "non_content_uri")
        }
        if (bytes.size > maxBytes) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, bytes.size)
        }
        if (failWriteOnCommit) {
            // Prior document bytes remain untouched on commit failure.
            return ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = "commit_failed")
        }
        docs[uri] = FakeDoc(bytes.copyOf(), SafStreamKind.REGULAR)
        return ServiceStatus.OK
    }

    override fun takePersistableGrant(uri: String, mode: PersistableGrantMode): ServiceStatus {
        if (!SafValidation.isValidContentUri(uri)) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        grants[uri] = (grants[uri] ?: 0) or mode.bits
        return ServiceStatus.OK
    }

    override fun releasePersistableGrant(uri: String): Boolean = grants.remove(uri) != null
    override fun activePersistableGrantCount(): Int = grants.size

    override fun share(request: ShareRequest): ServiceStatus {
        if (request.mimeType.isBlank()) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (request.contentUri != null && !SafValidation.isValidContentUri(request.contentUri)) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "share_non_content_uri")
        }
        if (request.contentUri == null && request.text.isNullOrEmpty()) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "empty_share")
        }
        shareCount++
        return ServiceStatus.OK
    }

    override fun close() {
        grants.clear()
    }
}

class FakeP1IntentBackend(
    private val allowedHosts: Set<String>,
    private val hasHandler: Boolean = true,
) : P1IntentBackend {
    override val serviceId = ServiceId.P1_INTENTS
    private val seenTokens = mutableSetOf<Long>()
    val deliveredEvents = mutableListOf<AppLinkEvent>()

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(
            serviceId,
            if (hasHandler) CapabilityState.AVAILABLE else CapabilityState.UNAVAILABLE,
            minApi = 28,
        )

    override fun dispatch(event: AppLinkEvent): ServiceStatus {
        if (!hasHandler) return ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "no_handler")
        if (event.scheme != "https" && event.scheme != "agni") {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "disallowed_scheme")
        }
        if (event.host !in allowedHosts) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "disallowed_host")
        }
        if (event.dedupeToken != 0L && !seenTokens.add(event.dedupeToken)) {
            // Repeat delivery handled idempotently without re-dispatching side effects.
            return ServiceStatus.OK
        }
        deliveredEvents.add(event)
        return ServiceStatus.OK
    }

    override fun close() {
        seenTokens.clear()
        deliveredEvents.clear()
    }
}

class FakeP1NotificationBackend(
    private val apiLevel: Int,
    var permissionGranted: Boolean,
) : P1NotificationBackend {
    override val serviceId = ServiceId.P1_NOTIFICATIONS
    private val channels = mutableMapOf<String, NotificationChannelSpec>()
    var postedCount: Int = 0
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val state = if (this.apiLevel >= 33 && !permissionGranted) {
            CapabilityState.PERMISSION_REQUIRED
        } else {
            CapabilityState.AVAILABLE
        }
        return ServiceCapability(serviceId, state, minApi = 28)
    }

    override fun registerChannel(spec: NotificationChannelSpec): ServiceStatus {
        if (spec.id.isBlank() || spec.importance !in 0..5) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        channels[spec.id] = spec
        return ServiceStatus.OK
    }

    override fun post(channelId: String, title: String, body: String): ServiceStatus {
        if (apiLevel >= 33 && !permissionGranted) {
            return ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "post_notifications")
        }
        val ch = channels[channelId] ?: return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "unknown_channel")
        if (!ch.enabled || ch.importance == 0) {
            return ServiceStatus.err(ServiceError.SETTINGS_REQUIRED, detail = "channel_disabled")
        }
        if (title.toByteArray(Charsets.UTF_8).size > 256 || body.toByteArray(Charsets.UTF_8).size > 2048) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, detail = "payload_too_large")
        }
        postedCount++
        return ServiceStatus.OK
    }

    override fun close() {
        channels.clear()
    }
}

class FakeP1ConnectivityBackend : P1ConnectivityBackend {
    override val serviceId = ServiceId.P1_CONNECTIVITY
    private var attached = false
    private var offlineOverride = false
    private val listeners = linkedSetOf<(ConnectivitySnapshot) -> Unit>()
    override var current: ConnectivitySnapshot = ConnectivitySnapshot.offline(0)
        private set
    override val effectiveOnline: Boolean
        get() = !offlineOverride && current.connected && current.validated

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun attach(): ServiceStatus {
        attached = true
        return ServiceStatus.OK
    }

    override fun detach() {
        attached = false
    }

    override fun setOfflineOverride(offline: Boolean) {
        offlineOverride = offline
    }

    override fun subscribe(listener: (ConnectivitySnapshot) -> Unit): Closeable {
        listeners.add(listener)
        return Closeable { listeners.remove(listener) }
    }

    fun emitForTest(snap: ConnectivitySnapshot): ServiceStatus {
        if (!attached) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        if (snap.generation < current.generation) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        current = snap
        listeners.toList().forEach { it(snap) }
        return ServiceStatus.OK
    }

    override fun close() {
        attached = false
        listeners.clear()
    }
}
