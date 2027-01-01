package com.agni.services.p0

import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus

class FakeP0LifecycleBackend(private val sessionGeneration: Int) : P0LifecycleBackend {
    override val serviceId = ServiceId.P0_LIFECYCLE
    override var phase: LifecyclePhase = LifecyclePhase.CREATED
        private set
    override var insets: SafeAreaInsets = SafeAreaInsets(0, 0, 0, 0, 0, 0, 0)
        private set
    override val isForeground: Boolean get() = phase == LifecyclePhase.RESUMED

    private data class QueuedTask(val id: Long, val deadlineNs: Long, val action: () -> Unit)
    private var nextId = 1L
    private val queue = mutableListOf<QueuedTask>()
    var droppedOnDestroy = 0
        private set
    var executedCount = 0
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun transition(next: LifecyclePhase): ServiceStatus {
        if (phase == LifecyclePhase.DESTROYED) {
            return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        }
        phase = next
        if (next == LifecyclePhase.DESTROYED) {
            droppedOnDestroy += queue.size
            queue.clear()
        }
        return ServiceStatus.OK
    }

    override fun updateInsets(next: SafeAreaInsets): ServiceStatus {
        if (!next.isValid || next.generation < insets.generation) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        insets = next
        return ServiceStatus.OK
    }

    override fun postMain(deadlineNs: Long, task: () -> Unit): ServiceResult<Long> {
        if (phase == LifecyclePhase.DESTROYED) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED))
        }
        if (queue.size >= 256) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED))
        }
        val id = nextId++
        queue.add(QueuedTask(id, deadlineNs, task))
        return ServiceResult.Success(id)
    }

    override fun drainDue(nowNs: Long, onMainThread: Boolean): ServiceStatus {
        if (!onMainThread) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "not_main_thread")
        if (phase == LifecyclePhase.DESTROYED) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        val due = queue.filter { it.deadlineNs <= nowNs }
        queue.removeAll { it.deadlineNs <= nowNs }
        due.forEach {
            it.action()
            executedCount++
        }
        return ServiceStatus.OK
    }

    override fun close() {
        transition(LifecyclePhase.DESTROYED)
    }
}

class FakeP0ImeBackend : P0ImeBackend {
    override val serviceId = ServiceId.P0_IME
    private var key: ImeEditorKey? = null
    private var sensitive: Boolean = false
    private var action: ImeAction = ImeAction.NONE
    var keyboardVisible: Boolean = false
        private set
    var composingStart: Int = -1
        private set
    var composingEnd: Int = -1
        private set
    var rejectedStaleCount: Long = 0L
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun bindEditor(key: ImeEditorKey, sensitive: Boolean, action: ImeAction): ServiceStatus {
        this.key = key
        this.sensitive = sensitive
        this.action = action
        this.composingStart = -1
        this.composingEnd = -1
        return ServiceStatus.OK
    }

    override fun applyCommand(key: ImeEditorKey, command: ImeCommand): ServiceStatus {
        val current = this.key
        if (current == null || current != key) {
            rejectedStaleCount++
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "stale_ime_key")
        }
        when (command) {
            ImeCommand.SHOW -> keyboardVisible = true
            ImeCommand.HIDE -> keyboardVisible = false
            ImeCommand.RESTART, ImeCommand.FINISH_COMPOSING -> {
                composingStart = -1
                composingEnd = -1
            }
        }
        return ServiceStatus.OK
    }

    override fun applyEdit(update: ImeEditUpdate): ServiceResult<ImeEditorKey> {
        val current = this.key
        if (current == null || current != update.key) {
            rejectedStaleCount++
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "stale_revision"))
        }
        if (update.selStartUtf16 < 0 || update.selEndUtf16 < update.selStartUtf16 || update.selEndUtf16 > update.textLenUtf16) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "bad_selection"))
        }
        if (update.composingStartUtf16 != -1 || update.composingEndUtf16 != -1) {
            if (update.composingStartUtf16 < 0 || update.composingEndUtf16 < update.composingStartUtf16 ||
                update.composingEndUtf16 > update.textLenUtf16
            ) {
                return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "bad_composing"))
            }
        }
        composingStart = update.composingStartUtf16
        composingEnd = update.composingEndUtf16
        val nextKey = current.copy(documentRevision = current.documentRevision + 1L)
        this.key = nextKey
        return ServiceResult.Success(nextKey)
    }

    override fun redactedPreview(key: ImeEditorKey, text: String): String =
        if (sensitive && this.key?.matchesIdentity(key) == true) "[REDACTED]" else text

    override fun close() {
        key = null
        keyboardVisible = false
        composingStart = -1
        composingEnd = -1
    }
}

class FakeP0StorageBackend(private val quotaBytes: Int = 16 * 1024 * 1024) : P0StorageBackend {
    override val serviceId = ServiceId.P0_STORAGE

    private class Slot(
        var version: Long,
        var checksum: Long,
        var data: ByteArray,
        var backupVersion: Long = 0L,
        var backupChecksum: Long = 0L,
        var backupData: ByteArray? = null,
    )

    private val slots = mutableMapOf<Pair<StorageRoot, String>, Slot>()
    var usedBytes: Int = 0
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun writeAtomic(root: StorageRoot, relativePath: String, bytes: ByteArray): ServiceStatus {
        if (!P0PathValidation.isValidRelativePath(relativePath)) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "invalid_path")
        }
        val k = root to relativePath
        val existing = slots[k]
        val newSum = P0PathValidation.fnv1a64(bytes)
        if (existing != null) {
            val oldTotal = existing.data.size + (existing.backupData?.size ?: 0)
            val nextTotal = bytes.size + existing.data.size
            if (usedBytes - oldTotal + nextTotal > quotaBytes) {
                return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, detail = "storage_full")
            }
            existing.backupData = existing.data
            existing.backupVersion = existing.version
            existing.backupChecksum = existing.checksum
            existing.data = bytes.copyOf()
            existing.version += 1L
            existing.checksum = newSum
            usedBytes = usedBytes - oldTotal + nextTotal
            return ServiceStatus.OK
        }
        if (usedBytes + bytes.size > quotaBytes) {
            return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, detail = "storage_full")
        }
        slots[k] = Slot(1L, newSum, bytes.copyOf())
        usedBytes += bytes.size
        return ServiceStatus.OK
    }

    override fun read(root: StorageRoot, relativePath: String): ServiceResult<StorageReadResult> {
        if (!P0PathValidation.isValidRelativePath(relativePath)) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "invalid_path"))
        }
        val slot = slots[root to relativePath]
            ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "not_found"))
        if (P0PathValidation.fnv1a64(slot.data) == slot.checksum) {
            return ServiceResult.Success(StorageReadResult(slot.version, false, slot.data.copyOf()))
        }
        val bk = slot.backupData
        if (bk != null && P0PathValidation.fnv1a64(bk) == slot.backupChecksum) {
            return ServiceResult.Success(StorageReadResult(slot.backupVersion, true, bk.copyOf()))
        }
        return ServiceResult.Failure(ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = "corrupt_no_backup"))
    }

    override fun delete(root: StorageRoot, relativePath: String): ServiceStatus {
        if (!P0PathValidation.isValidRelativePath(relativePath)) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        val removed = slots.remove(root to relativePath) ?: return ServiceStatus.OK
        usedBytes -= removed.data.size + (removed.backupData?.size ?: 0)
        return ServiceStatus.OK
    }

    fun corruptCurrentForTest(root: StorageRoot, relativePath: String): Boolean {
        val slot = slots[root to relativePath] ?: return false
        if (slot.data.isEmpty()) return false
        slot.data[0] = (slot.data[0].toInt() xor 0xFF).toByte()
        return true
    }

    override fun close() = Unit
}

class FakeP0ClipboardBackend : P0ClipboardBackend {
    override val serviceId = ServiceId.P0_CLIPBOARD
    private var text: String = ""
    var sensitive: Boolean = false

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun writePlainText(text: String, isForeground: Boolean, fromSensitiveField: Boolean): ServiceStatus {
        if (!isForeground) return ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "background")
        if (fromSensitiveField) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "sensitive_field")
        return when (val clean = P0PathValidation.toPlainText(text)) {
            is ServiceResult.Success -> {
                this.text = clean.value
                this.sensitive = false
                ServiceStatus.OK
            }
            is ServiceResult.Failure -> clean.status
        }
    }

    override fun readPlainText(isForeground: Boolean, allowSensitive: Boolean): ServiceResult<ClipboardReadResult> {
        if (!isForeground) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "background"))
        }
        if (sensitive && !allowSensitive) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "sensitive_clip"))
        }
        return ServiceResult.Success(ClipboardReadResult(text, sensitive))
    }

    override fun close() = Unit
}

class FakeP0PermissionsBackend : P0PermissionsBackend {
    override val serviceId = ServiceId.P0_PERMISSIONS
    private val states = mutableMapOf<String, PermissionState>()
    private var activePromptRequestId: Long = 0L

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun status(permission: String): PermissionState = states[permission] ?: PermissionState.UNREQUESTED

    override fun beginRequest(permission: String, requestId: Long): ServiceStatus {
        if (permission.isBlank() || requestId <= 0L) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (status(permission) == PermissionState.DENIED_PERMANENTLY) {
            return ServiceStatus.err(ServiceError.SETTINGS_REQUIRED)
        }
        if (activePromptRequestId != 0L) return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED)
        activePromptRequestId = requestId
        return ServiceStatus.OK
    }

    override fun resolveRequest(
        requestId: Long,
        permission: String,
        state: PermissionState,
        rationaleShown: Boolean,
    ): ServiceStatus {
        if (activePromptRequestId != requestId) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        activePromptRequestId = 0L
        states[permission] = state
        return ServiceStatus.OK
    }

    override fun onRevoked(permission: String) {
        states[permission] = PermissionState.REVOKED
    }

    override fun onRecreated() {
        // Clears in-flight tracking WITHOUT auto-reissuing prompt.
        activePromptRequestId = 0L
    }

    override fun close() {
        activePromptRequestId = 0L
    }
}
