package com.agni.services.core

import java.io.Closeable
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * Per-host-session coordinator (NO global Activity singleton!).
 *
 * Enforces:
 * - Consistent ActivityResultLauncher registration strictly BEFORE STARTED
 * - Single conflicting dialog admission guard
 * - Atomic single terminal outcome per request (`completed | cancelled | failed`)
 * - Immediate release of late handles/resources arriving after cancel/close
 * - Observer subscription tracking with idempotent close
 * - Restart reconciliation WITHOUT auto-reissuing prompts, purchases, or shares
 */
class HostCoordinator(
    val sessionGeneration: Int,
    val apiLevel: Int,
    private val maxInflight: Int = 64,
    private val maxPersistedOps: Int = 128,
) : Closeable {
    private val lock = Any()
    private val closed = AtomicBoolean(false)
    private var launchersLocked = false
    private val registeredLaunchers = linkedSetOf<String>()
    private var activeDialogRequestId: Long = 0L

    private val nextRequestId = AtomicLong(1L)
    private val nextObserverId = AtomicLong(1L)
    private val liveHandles = AtomicLong(0L)
    private val releasedHandles = AtomicLong(0L)

    private class RequestEntry(
        val request: ServiceRequest,
        val state: AtomicReference<TerminalState> = AtomicReference(TerminalState.PENDING),
        var terminalError: ServiceError = ServiceError.OK,
        var cancelReason: CancelReason = CancelReason.NONE,
        val cancelListeners: MutableList<(CancelReason) -> Unit> = mutableListOf(),
        var handle: Closeable? = null,
        var handleReleased: Boolean = false,
    )

    private val requests = linkedMapOf<Long, RequestEntry>()
    private val observers = linkedMapOf<Long, () -> Unit>()
    private val persistedOps = mutableListOf<PersistedOp>()
    private val backends = mutableListOf<HostServiceBackend>()

    val isClosed: Boolean get() = closed.get()
    val liveHandleCount: Long get() = liveHandles.get()
    val releasedHandleCount: Long get() = releasedHandles.get()
    val liveObserverCount: Int get() = synchronized(lock) { observers.size }
    val activeDialogRequest: Long get() = synchronized(lock) { activeDialogRequestId }

    fun registerBackend(backend: HostServiceBackend): ServiceStatus {
        synchronized(lock) {
            if (closed.get()) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
            backends.add(backend)
            return ServiceStatus.OK
        }
    }

    fun capabilitiesSnapshot(): CapabilitiesSnapshot {
        val caps = synchronized(lock) {
            backends.map { it.capabilities(apiLevel, sessionGeneration) }
        }
        return CapabilitiesSnapshot(
            schemaVersion = WireCodecV1.SCHEMA_VERSION,
            apiLevel = apiLevel,
            sessionGeneration = sessionGeneration,
            entries = caps,
        )
    }

    /**
     * ActivityResultLauncher registration guard: MUST happen strictly before STARTED.
     */
    fun registerLauncher(key: String): ServiceStatus {
        if (key.isBlank()) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "empty_key")
        synchronized(lock) {
            if (closed.get()) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
            if (launchersLocked) {
                return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, detail = "launcher_after_started")
            }
            registeredLaunchers.add(key)
            return ServiceStatus.OK
        }
    }

    fun hasLauncher(key: String): Boolean = synchronized(lock) { key in registeredLaunchers }

    fun markStarted() {
        synchronized(lock) { launchersLocked = true }
    }

    fun submit(
        serviceId: ServiceId,
        usesDialog: Boolean = false,
        initialHandle: Closeable? = null,
    ): ServiceResult<Pair<ServiceRequest, CancellationToken>> {
        synchronized(lock) {
            if (closed.get()) {
                safeClose(initialHandle)
                return ServiceResult.Failure(ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED))
            }
            val pending = requests.values.count { it.state.get() == TerminalState.PENDING }
            if (pending >= maxInflight) {
                safeClose(initialHandle)
                return ServiceResult.Failure(ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, detail = "max_inflight"))
            }
            if (usesDialog && activeDialogRequestId != 0L) {
                safeClose(initialHandle)
                return ServiceResult.Failure(ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, detail = "dialog_active"))
            }
            val reqId = nextRequestId.getAndIncrement()
            val req = ServiceRequest(reqId, serviceId, sessionGeneration, usesDialog)
            val entry = RequestEntry(req, handle = initialHandle)
            if (initialHandle != null) {
                liveHandles.incrementAndGet()
            }
            if (usesDialog) {
                activeDialogRequestId = reqId
            }
            requests[reqId] = entry
            val token = object : CancellationToken {
                override val isCancelled: Boolean get() = entry.state.get() == TerminalState.CANCELLED
                override val reason: CancelReason get() = synchronized(lock) { entry.cancelReason }
                override fun onCancel(listener: (CancelReason) -> Unit): Closeable {
                    var invokeNow: CancelReason? = null
                    synchronized(lock) {
                        if (entry.state.get() == TerminalState.CANCELLED) {
                            invokeNow = entry.cancelReason
                        } else {
                            entry.cancelListeners.add(listener)
                        }
                    }
                    invokeNow?.let { listener(it) }
                    return Closeable {
                        synchronized(lock) { entry.cancelListeners.remove(listener) }
                    }
                }
            }
            return ServiceResult.Success(req to token)
        }
    }

    /**
     * Completes a request atomically (first terminal transition wins).
     * Any `lateHandle` arriving after cancellation/completion/close is immediately closed!
     */
    fun complete(
        requestId: Long,
        error: ServiceError = ServiceError.OK,
        lateHandle: Closeable? = null,
    ): Boolean {
        var handleToClose: Closeable?
        val won: Boolean
        synchronized(lock) {
            val entry = requests[requestId]
            if (entry == null) {
                if (lateHandle != null) {
                    releasedHandles.incrementAndGet()
                }
                handleToClose = lateHandle
                won = false
            } else {
                val targetState = if (error == ServiceError.OK) TerminalState.COMPLETED else TerminalState.FAILED
                if (!entry.state.compareAndSet(TerminalState.PENDING, targetState)) {
                    if (lateHandle != null) {
                        releasedHandles.incrementAndGet()
                    }
                    handleToClose = lateHandle
                    won = false
                } else {
                    entry.terminalError = error
                    entry.cancelListeners.clear()
                    handleToClose = takeHandleLocked(entry) ?: lateHandle
                    if (handleToClose === lateHandle && lateHandle != null) {
                        releasedHandles.incrementAndGet()
                    } else if (lateHandle != null) {
                        // Also close lateHandle when initial handle already existed.
                        safeClose(lateHandle)
                        releasedHandles.incrementAndGet()
                    }
                    if (entry.request.usesDialog && activeDialogRequestId == requestId) {
                        activeDialogRequestId = 0L
                    }
                    won = true
                }
            }
        }
        safeClose(handleToClose)
        return won
    }

    fun cancel(requestId: Long, reason: CancelReason = CancelReason.USER): Boolean {
        val err = if (reason == CancelReason.USER) ServiceError.USER_CANCELLED else ServiceError.LIFECYCLE_CANCELLED
        val listeners: List<(CancelReason) -> Unit>
        val handleToClose: Closeable?
        synchronized(lock) {
            val entry = requests[requestId] ?: return false
            if (!entry.state.compareAndSet(TerminalState.PENDING, TerminalState.CANCELLED)) {
                return false
            }
            entry.terminalError = err
            entry.cancelReason = reason
            handleToClose = takeHandleLocked(entry)
            if (entry.request.usesDialog && activeDialogRequestId == requestId) {
                activeDialogRequestId = 0L
            }
            listeners = entry.cancelListeners.toList()
            entry.cancelListeners.clear()
        }
        safeClose(handleToClose)
        listeners.forEach { it(reason) }
        return true
    }

    fun stateOf(requestId: Long): TerminalState? = synchronized(lock) { requests[requestId]?.state?.get() }
    fun errorOf(requestId: Long): ServiceError? = synchronized(lock) { requests[requestId]?.terminalError }

    fun trackObserver(onUnsubscribe: () -> Unit): ServiceResult<SubscriptionHandle> {
        synchronized(lock) {
            if (closed.get()) {
                return ServiceResult.Failure(ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED))
            }
            val id = nextObserverId.getAndIncrement()
            observers[id] = onUnsubscribe
            return ServiceResult.Success(
                object : SubscriptionHandle {
                    private val subClosed = AtomicBoolean(false)
                    override val observerId: Long = id
                    override val isClosed: Boolean get() = subClosed.get()
                    override fun close() {
                        if (subClosed.compareAndSet(false, true)) {
                            val cb = synchronized(lock) { observers.remove(id) }
                            cb?.invoke()
                        }
                    }
                },
            )
        }
    }

    fun recordPersistedOp(op: PersistedOp): ServiceStatus {
        synchronized(lock) {
            if (persistedOps.size >= maxPersistedOps) {
                return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED, detail = "max_persisted_ops")
            }
            persistedOps.add(op)
            return ServiceStatus.OK
        }
    }

    fun reconcilePersistedOps(): List<ReconcileOutcome> {
        val snapshot = synchronized(lock) { persistedOps.toList() }
        return snapshot.map { OpReconciler.reconcile(it) }
    }

    fun isClean(): Boolean = synchronized(lock) {
        liveHandles.get() == 0L && observers.isEmpty() && activeDialogRequestId == 0L
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        val toCancel: List<Long>
        val obsCallbacks: List<() -> Unit>
        val backendsToClose: List<HostServiceBackend>
        synchronized(lock) {
            toCancel = requests.entries
                .filter { it.value.state.get() == TerminalState.PENDING }
                .map { it.key }
            obsCallbacks = observers.values.toList()
            observers.clear()
            backendsToClose = backends.toList()
            backends.clear()
            activeDialogRequestId = 0L
        }
        toCancel.forEach { cancel(it, CancelReason.SESSION_CLOSED) }
        obsCallbacks.forEach { it() }
        backendsToClose.forEach { safeClose(it) }
    }

    private fun takeHandleLocked(entry: RequestEntry): Closeable? {
        if (entry.handleReleased) return null
        val h = entry.handle ?: return null
        entry.handle = null
        entry.handleReleased = true
        liveHandles.decrementAndGet()
        releasedHandles.incrementAndGet()
        return h
    }

    private fun safeClose(c: Closeable?) {
        if (c == null) return
        try {
            c.close()
        } catch (_: Throwable) {
            // Swallow close failure to guarantee remaining handles still release.
        }
    }
}
