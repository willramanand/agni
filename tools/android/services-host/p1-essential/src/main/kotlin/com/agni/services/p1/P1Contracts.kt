package com.agni.services.p1

import com.agni.services.core.CancellationToken
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus
import java.io.Closeable
import java.io.InputStream

enum class SafStreamKind(val code: Int) {
    REGULAR(0), UNKNOWN_LENGTH(1), VIRTUAL(2), CLOUD(3), NON_SEEKABLE(4)
}

enum class PersistableGrantMode(val bits: Int) {
    READ(1), WRITE(2), READ_WRITE(3)
}

data class SafDocumentMeta(
    val uri: String,
    val displayName: String,
    val mimeType: String,
    val declaredSizeBytes: Long?, // null for unknown-length / virtual / cloud streams
    val streamKind: SafStreamKind,
)

data class SafReadResult(
    val uri: String,
    val bytes: ByteArray,
    val streamKind: SafStreamKind,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is SafReadResult) return false
        return uri == other.uri && streamKind == other.streamKind && bytes.contentEquals(other.bytes)
    }

    override fun hashCode(): Int = 31 * (31 * uri.hashCode() + streamKind.hashCode()) + bytes.contentHashCode()
}

data class ShareRequest(
    val mimeType: String,
    val text: String? = null,
    val contentUri: String? = null,
    val subject: String = "",
)

enum class IntentDelivery(val code: Int) { COLD(0), WARM(1), REPEAT(2) }

data class AppLinkEvent(
    val delivery: IntentDelivery,
    val scheme: String,
    val host: String,
    val path: String,
    val dedupeToken: Long = 0L,
)

data class NotificationChannelSpec(
    val id: String,
    val name: String,
    val enabled: Boolean,
    val importance: Int,
)

enum class NetworkTransport(val code: Int) { NONE(0), WIFI(1), CELLULAR(2), ETHERNET(3), OTHER(4) }

data class ConnectivitySnapshot(
    val connected: Boolean,
    val validated: Boolean,
    val metered: Boolean,
    val transport: NetworkTransport,
    val generation: Int,
) {
    companion object {
        fun offline(generation: Int = 0) =
            ConnectivitySnapshot(false, false, false, NetworkTransport.NONE, generation)
    }
}

/**
 * Incremental RFC 3629 UTF-8 validator preserving state across arbitrary chunk boundaries.
 * Rejects overlong encodings, UTF-16 surrogates, code points > U+10FFFF, and truncated EOF.
 */
class StreamingUtf8Validator {
    private var remaining = 0
    private var codepoint = 0
    private var minCodepoint = 0
    var failed: Boolean = false
        private set
    var totalBytes: Long = 0L
        private set

    fun feed(chunk: ByteArray, offset: Int = 0, length: Int = chunk.size - offset): Boolean {
        if (failed) return false
        for (i in offset until offset + length) {
            if (!feedByte(chunk[i].toInt() and 0xFF)) return false
        }
        return true
    }

    fun feedByte(b: Int): Boolean {
        if (failed) return false
        totalBytes++
        if (remaining == 0) {
            when {
                b <= 0x7F -> return true
                b in 0xC2..0xDF -> {
                    remaining = 1
                    codepoint = b and 0x1F
                    minCodepoint = 0x80
                    return true
                }
                b in 0xE0..0xEF -> {
                    remaining = 2
                    codepoint = b and 0x0F
                    minCodepoint = 0x800
                    return true
                }
                b in 0xF0..0xF4 -> {
                    remaining = 3
                    codepoint = b and 0x07
                    minCodepoint = 0x10000
                    return true
                }
                else -> {
                    failed = true
                    return false
                }
            }
        }
        if ((b and 0xC0) != 0x80) {
            failed = true
            return false
        }
        codepoint = (codepoint shl 6) or (b and 0x3F)
        remaining--
        if (remaining == 0) {
            if (codepoint < minCodepoint || codepoint in 0xD800..0xDFFF || codepoint > 0x10FFFF) {
                failed = true
                return false
            }
        }
        return true
    }

    fun finish(): Boolean {
        if (failed || remaining != 0) {
            failed = true
            return false
        }
        return true
    }
}

object SafValidation {
    const val DEFAULT_MAX_BYTES = 8 * 1024 * 1024

    /** Accepts ONLY content:// URIs; NEVER requires physical file paths. */
    fun isValidContentUri(uri: String): Boolean =
        uri.length > "content://".length && uri.startsWith("content://") && uri.indexOf('\u0000') < 0

    /**
     * Reads a scoped stream enforcing `maxBytes` even when length is unknown/virtual/cloud/non-seekable,
     * checks cancellation between chunks, validates UTF-8 incrementally, and ALWAYS closes `stream`.
     */
    fun readBoundedStream(
        uri: String,
        stream: InputStream,
        streamKind: SafStreamKind,
        maxBytes: Int = DEFAULT_MAX_BYTES,
        validateUtf8: Boolean = true,
        cancellation: CancellationToken? = null,
        chunkSize: Int = 4096,
    ): ServiceResult<SafReadResult> {
        if (!isValidContentUri(uri)) {
            safeClose(stream)
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "non_content_uri"))
        }
        val validator = if (validateUtf8) StreamingUtf8Validator() else null
        val out = java.io.ByteArrayOutputStream()
        val buf = ByteArray(chunkSize.coerceIn(1, 65_536))
        var total = 0
        try {
            stream.use { input ->
                while (true) {
                    if (cancellation?.isCancelled == true) {
                        return ServiceResult.Failure(ServiceStatus.err(ServiceError.USER_CANCELLED, detail = "mid_read_cancel"))
                    }
                    val n = input.read(buf)
                    if (n < 0) break
                    if (n == 0) continue
                    if (n > maxBytes - total) {
                        return ServiceResult.Failure(ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, total + n, "exceeds_limit"))
                    }
                    if (validator != null && !validator.feed(buf, 0, n)) {
                        return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, total, "invalid_utf8"))
                    }
                    out.write(buf, 0, n)
                    total += n
                }
            }
            if (validator != null && !validator.finish()) {
                return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, total, "truncated_utf8"))
            }
            return ServiceResult.Success(SafReadResult(uri, out.toByteArray(), streamKind))
        } catch (_: Throwable) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = "stream_read_error"))
        }
    }

    private fun safeClose(c: Closeable) {
        try { c.close() } catch (_: Throwable) {}
    }
}

interface P1SafBackend : HostServiceBackend {
    fun readDocument(
        uri: String,
        maxBytes: Int = SafValidation.DEFAULT_MAX_BYTES,
        validateUtf8: Boolean = true,
        cancellation: CancellationToken? = null,
    ): ServiceResult<SafReadResult>

    fun writeDocumentTransactional(uri: String, bytes: ByteArray, maxBytes: Int = SafValidation.DEFAULT_MAX_BYTES): ServiceStatus
    fun takePersistableGrant(uri: String, mode: PersistableGrantMode): ServiceStatus
    fun releasePersistableGrant(uri: String): Boolean
    fun activePersistableGrantCount(): Int
    fun share(request: ShareRequest): ServiceStatus
}

interface P1IntentBackend : HostServiceBackend {
    fun dispatch(event: AppLinkEvent): ServiceStatus
}

interface P1NotificationBackend : HostServiceBackend {
    fun registerChannel(spec: NotificationChannelSpec): ServiceStatus
    fun post(channelId: String, title: String, body: String): ServiceStatus
}

interface P1ConnectivityBackend : HostServiceBackend {
    val current: ConnectivitySnapshot
    val effectiveOnline: Boolean
    fun attach(): ServiceStatus
    fun detach()
    fun setOfflineOverride(offline: Boolean)
    fun subscribe(listener: (ConnectivitySnapshot) -> Unit): Closeable
}
