package com.agni.services.p0

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.PersistableBundle
import android.view.View
import android.view.inputmethod.InputMethodManager
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceResult
import com.agni.services.core.ServiceStatus
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicLong

/**
 * Real Android framework adapter for P0 Core Services (API 28+).
 * Uses NO global Activity singleton; caller holds context/view lifetime explicitly.
 */
class AndroidP0StorageAdapter(private val appContext: Context) : P0StorageBackend {
    override val serviceId = ServiceId.P0_STORAGE

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    private fun rootDir(root: StorageRoot): File = when (root) {
        StorageRoot.FILES -> appContext.filesDir
        StorageRoot.CACHE -> appContext.cacheDir
        StorageRoot.TEMP -> File(appContext.cacheDir, "agni-tmp").apply { mkdirs() }
    }

    private fun resolveSafe(root: StorageRoot, rel: String): File? {
        if (!P0PathValidation.isValidRelativePath(rel)) return null
        val base = rootDir(root).canonicalFile
        val target = File(base, rel).canonicalFile
        return if (target.path.startsWith(base.path + File.separator)) target else null
    }

    override fun writeAtomic(root: StorageRoot, relativePath: String, bytes: ByteArray): ServiceStatus {
        val target = resolveSafe(root, relativePath)
            ?: return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "invalid_path")
        target.parentFile?.mkdirs()
        val backup = File(target.parentFile, "${target.name}.bak")
        val tmp = File(target.parentFile, "${target.name}.tmp")
        return try {
            val prevVer = readEnvelopeVersion(target) ?: 0L
            val envelope = encodeEnvelope(prevVer + 1L, bytes)
            FileOutputStream(tmp).use { out ->
                out.write(envelope)
                out.fd.sync()
            }
            if (target.exists() && isEnvelopeValid(target)) {
                target.copyTo(backup, overwrite = true)
            }
            if (!tmp.renameTo(target)) {
                tmp.copyTo(target, overwrite = true)
                tmp.delete()
            }
            ServiceStatus.OK
        } catch (e: IOException) {
            tmp.delete()
            // Do NOT parse localized exception message strings.
            ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = "io_write_failed")
        }
    }

    override fun read(root: StorageRoot, relativePath: String): ServiceResult<StorageReadResult> {
        val target = resolveSafe(root, relativePath)
            ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "invalid_path"))
        val backup = File(target.parentFile, "${target.name}.bak")
        if (!target.exists() && !backup.exists()) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "not_found"))
        }
        decodeEnvelope(target)?.let {
            return ServiceResult.Success(StorageReadResult(it.first, false, it.second))
        }
        decodeEnvelope(backup)?.let {
            return ServiceResult.Success(StorageReadResult(it.first, true, it.second))
        }
        return ServiceResult.Failure(ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = "corrupt_no_backup"))
    }

    override fun delete(root: StorageRoot, relativePath: String): ServiceStatus {
        val target = resolveSafe(root, relativePath)
            ?: return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        val backup = File(target.parentFile, "${target.name}.bak")
        val tmp = File(target.parentFile, "${target.name}.tmp")
        target.delete()
        backup.delete()
        tmp.delete()
        return ServiceStatus.OK
    }

    override fun close() = Unit

    private fun encodeEnvelope(version: Long, payload: ByteArray): ByteArray {
        val sum = P0PathValidation.fnv1a64(payload)
        val buf = ByteBuffer.allocate(16 + payload.size)
        buf.putLong(version)
        buf.putLong(sum)
        buf.put(payload)
        return buf.array()
    }

    private fun decodeEnvelope(file: File): Pair<Long, ByteArray>? {
        if (!file.exists()) return null
        return try {
            val raw = file.readBytes()
            if (raw.size < 16) return null
            val buf = ByteBuffer.wrap(raw)
            val version = buf.getLong()
            val expectedSum = buf.getLong()
            val payload = ByteArray(raw.size - 16)
            buf.get(payload)
            if (P0PathValidation.fnv1a64(payload) != expectedSum) null else version to payload
        } catch (_: IOException) {
            null
        }
    }

    private fun readEnvelopeVersion(file: File): Long? = decodeEnvelope(file)?.first
    private fun isEnvelopeValid(file: File): Boolean = decodeEnvelope(file) != null
}

class AndroidP0ClipboardAdapter(private val appContext: Context) : P0ClipboardBackend {
    override val serviceId = ServiceId.P0_CLIPBOARD
    private val clipboard: ClipboardManager?
        get() = appContext.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability =
        ServiceCapability(
            serviceId,
            if (clipboard != null) CapabilityState.AVAILABLE else CapabilityState.UNAVAILABLE,
            minApi = 28,
        )

    override fun writePlainText(text: String, isForeground: Boolean, fromSensitiveField: Boolean): ServiceStatus {
        if (!isForeground) return ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "background")
        if (fromSensitiveField) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "sensitive_field")
        val cm = clipboard ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        return when (val clean = P0PathValidation.toPlainText(text)) {
            is ServiceResult.Success -> {
                val clip = ClipData.newPlainText("agni", clean.value)
                cm.setPrimaryClip(clip)
                ServiceStatus.OK
            }
            is ServiceResult.Failure -> clean.status
        }
    }

    override fun readPlainText(isForeground: Boolean, allowSensitive: Boolean): ServiceResult<ClipboardReadResult> {
        if (!isForeground) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "background"))
        }
        val cm = clipboard ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE))
        val desc = cm.primaryClipDescription
        val isSensitive = if (Build.VERSION.SDK_INT >= 33) {
            desc?.extras?.getBoolean("android.content.extra.IS_SENSITIVE", false) ?: false
        } else {
            false
        }
        if (isSensitive && !allowSensitive) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "sensitive_clip"))
        }
        val clip = cm.primaryClip ?: return ServiceResult.Success(ClipboardReadResult("", isSensitive))
        if (clip.itemCount == 0) return ServiceResult.Success(ClipboardReadResult("", isSensitive))
        val coerced = clip.getItemAt(0).coerceToText(appContext)?.toString() ?: ""
        return ServiceResult.Success(ClipboardReadResult(coerced, isSensitive))
    }

    fun markSensitiveClip(clip: ClipData) {
        if (Build.VERSION.SDK_INT >= 33) {
            val extras = PersistableBundle().apply {
                putBoolean("android.content.extra.IS_SENSITIVE", true)
            }
            clip.description.extras = extras
        }
    }

    override fun close() = Unit
}

class AndroidP0MainScheduler(private val sessionGeneration: Int) {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val nextTaskId = AtomicLong(1L)
    @Volatile private var closed = false

    fun post(delayMs: Long = 0L, task: () -> Unit): ServiceResult<Long> {
        if (closed) return ServiceResult.Failure(ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED))
        val id = nextTaskId.getAndIncrement()
        val ok = mainHandler.postDelayed({ if (!closed) task() }, delayMs.coerceAtLeast(0L))
        return if (ok) {
            ServiceResult.Success(id)
        } else {
            ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE))
        }
    }

    fun isMainThread(): Boolean = Looper.myLooper() == Looper.getMainLooper()

    fun close() {
        closed = true
        mainHandler.removeCallbacksAndMessages(null)
    }
}

class AndroidP0ImeBridge(private val targetView: View) : P0ImeBackend {
    override val serviceId = ServiceId.P0_IME
    private var key: ImeEditorKey? = null
    private var sensitive: Boolean = false
    private val imm: InputMethodManager?
        get() = targetView.context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability =
        ServiceCapability(
            serviceId,
            if (imm != null) CapabilityState.AVAILABLE else CapabilityState.UNAVAILABLE,
            minApi = 28,
        )

    override fun bindEditor(key: ImeEditorKey, sensitive: Boolean, action: ImeAction): ServiceStatus {
        this.key = key
        this.sensitive = sensitive
        return ServiceStatus.OK
    }

    override fun applyCommand(key: ImeEditorKey, command: ImeCommand): ServiceStatus {
        val current = this.key ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        if (current != key) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "stale_ime_key")
        val manager = imm ?: return ServiceStatus.err(ServiceError.UNAVAILABLE)
        when (command) {
            ImeCommand.SHOW -> manager.showSoftInput(targetView, 0)
            ImeCommand.HIDE -> manager.hideSoftInputFromWindow(targetView.windowToken, 0)
            ImeCommand.RESTART -> manager.restartInput(targetView)
            ImeCommand.FINISH_COMPOSING -> manager.updateSelection(targetView, 0, 0, -1, -1)
        }
        return ServiceStatus.OK
    }

    override fun applyEdit(update: ImeEditUpdate): ServiceResult<ImeEditorKey> {
        val current = this.key ?: return ServiceResult.Failure(ServiceStatus.err(ServiceError.UNAVAILABLE))
        if (current != update.key) {
            return ServiceResult.Failure(ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "stale_revision"))
        }
        imm?.updateSelection(
            targetView,
            update.selStartUtf16,
            update.selEndUtf16,
            update.composingStartUtf16,
            update.composingEndUtf16,
        )
        val next = current.copy(documentRevision = current.documentRevision + 1L)
        this.key = next
        return ServiceResult.Success(next)
    }

    override fun redactedPreview(key: ImeEditorKey, text: String): String =
        if (sensitive && this.key?.matchesIdentity(key) == true) "[REDACTED]" else text

    override fun close() {
        key = null
    }
}
