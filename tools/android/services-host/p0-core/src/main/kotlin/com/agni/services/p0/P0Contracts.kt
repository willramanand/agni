package com.agni.services.p0

import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus

enum class LifecyclePhase(val code: Int) {
    CREATED(0), STARTED(1), RESUMED(2), PAUSED(3), STOPPED(4), DESTROYED(5)
}

data class SafeAreaInsets(
    val top: Int,
    val bottom: Int,
    val left: Int,
    val right: Int,
    val imeBottom: Int,
    val cutoutTop: Int,
    val generation: Int,
) {
    val isValid: Boolean get() = top >= 0 && bottom >= 0 && left >= 0 && right >= 0 && imeBottom >= 0 && cutoutTop >= 0
}

enum class ImeAction(val code: Int) { NONE(0), DONE(1), NEXT(2), SEARCH(3), SEND(4) }
enum class ImeCommand(val code: Int) { SHOW(1), HIDE(2), RESTART(3), FINISH_COMPOSING(4) }

data class ImeEditorKey(
    val sessionGeneration: Int,
    val editorId: Long,
    val editorGeneration: Int,
    val documentRevision: Long,
) {
    fun matchesIdentity(other: ImeEditorKey): Boolean =
        sessionGeneration == other.sessionGeneration &&
            editorId == other.editorId &&
            editorGeneration == other.editorGeneration
}

data class ImeEditUpdate(
    val key: ImeEditorKey,
    val textLenUtf16: Int,
    val selStartUtf16: Int,
    val selEndUtf16: Int,
    val composingStartUtf16: Int,
    val composingEndUtf16: Int,
)

enum class StorageRoot(val code: Int) { FILES(0), CACHE(1), TEMP(2) }

data class StorageReadResult(
    val version: Long,
    val recoveredFromBackup: Boolean,
    val bytes: ByteArray,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is StorageReadResult) return false
        return version == other.version &&
            recoveredFromBackup == other.recoveredFromBackup &&
            bytes.contentEquals(other.bytes)
    }

    override fun hashCode(): Int =
        31 * (31 * version.hashCode() + recoveredFromBackup.hashCode()) + bytes.contentHashCode()
}

data class ClipboardReadResult(
    val text: String,
    val wasSensitive: Boolean,
)

enum class PermissionState(val code: Int) {
    UNREQUESTED(0), GRANTED(1), DENIED(2), DENIED_PERMANENTLY(3), REVOKED(4)
}

interface P0LifecycleBackend : HostServiceBackend {
    val phase: LifecyclePhase
    val insets: SafeAreaInsets
    val isForeground: Boolean
    fun transition(next: LifecyclePhase): ServiceStatus
    fun updateInsets(next: SafeAreaInsets): ServiceStatus
    fun postMain(deadlineNs: Long, task: () -> Unit): ServiceResult<Long>
    fun drainDue(nowNs: Long, onMainThread: Boolean): ServiceStatus
}

interface P0ImeBackend : HostServiceBackend {
    fun bindEditor(key: ImeEditorKey, sensitive: Boolean, action: ImeAction): ServiceStatus
    fun applyCommand(key: ImeEditorKey, command: ImeCommand): ServiceStatus
    fun applyEdit(update: ImeEditUpdate): ServiceResult<ImeEditorKey>
    fun redactedPreview(key: ImeEditorKey, text: String): String
}

interface P0StorageBackend : HostServiceBackend {
    fun writeAtomic(root: StorageRoot, relativePath: String, bytes: ByteArray): ServiceStatus
    fun read(root: StorageRoot, relativePath: String): ServiceResult<StorageReadResult>
    fun delete(root: StorageRoot, relativePath: String): ServiceStatus
}

interface P0ClipboardBackend : HostServiceBackend {
    fun writePlainText(text: String, isForeground: Boolean, fromSensitiveField: Boolean): ServiceStatus
    fun readPlainText(isForeground: Boolean, allowSensitive: Boolean = false): ServiceResult<ClipboardReadResult>
}

interface P0PermissionsBackend : HostServiceBackend {
    fun status(permission: String): PermissionState
    fun beginRequest(permission: String, requestId: Long): ServiceStatus
    fun resolveRequest(requestId: Long, permission: String, state: PermissionState, rationaleShown: Boolean): ServiceStatus
    fun onRevoked(permission: String)
    fun onRecreated()
}

object P0PathValidation {
    fun isValidRelativePath(path: String): Boolean {
        if (path.isEmpty() || path.startsWith('/') || path.startsWith('\\')) return false
        val segments = path.split('/')
        for (seg in segments) {
            if (seg.isEmpty() || seg == ".." || seg.contains('\\') || seg.contains(':') || seg.indexOf('\u0000') >= 0) {
                return false
            }
        }
        return true
    }

    fun fnv1a64(bytes: ByteArray): Long {
        var h = -0x340d631b7bdddcdbL // 0xcbf29ce484222325u
        for (b in bytes) {
            h = h xor (b.toLong() and 0xFFL)
            h *= 0x100000001b3L
        }
        return h
    }

    fun toPlainText(input: String, maxBytes: Int = 65_536): ServiceResult<String> {
        val rawBytes = input.toByteArray(Charsets.UTF_8)
        if (rawBytes.size > maxBytes) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, rawBytes.size))
        }
        val sb = StringBuilder(input.length)
        for (ch in input) {
            val code = ch.code
            if (ch == '\t' || ch == '\n' || ch == '\r' || (code >= 0x20 && code != 0x7F)) {
                sb.append(ch)
            }
        }
        return ServiceResult.Success(sb.toString())
    }
}
