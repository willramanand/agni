package com.agni.services.core

import java.io.Closeable

data class ServiceStatus(
    val error: ServiceError,
    val subcode: Int = 0,
    val detail: String = "",
) {
    val isOk: Boolean get() = error == ServiceError.OK

    companion object {
        val OK = ServiceStatus(ServiceError.OK)
        fun err(error: ServiceError, subcode: Int = 0, detail: String = "") =
            ServiceStatus(error, subcode, detail)
    }
}

sealed interface ServiceResult<out T> {
    data class Success<T>(val value: T) : ServiceResult<T>
    data class Failure(val status: ServiceStatus) : ServiceResult<Nothing>

    val isOk: Boolean get() = this is Success
    val error: ServiceError get() = when (this) {
        is Success -> ServiceError.OK
        is Failure -> status.error
    }

    fun getOrNull(): T? = (this as? Success)?.value
}

data class ServiceCapability(
    val serviceId: ServiceId,
    val state: CapabilityState,
    val minApi: Int = 28,
    val featureFlags: Int = 0,
)

data class CapabilitiesSnapshot(
    val schemaVersion: Int = WireCodecV1.SCHEMA_VERSION,
    val apiLevel: Int,
    val sessionGeneration: Int,
    val entries: List<ServiceCapability>,
) {
    private val byId: Map<ServiceId, ServiceCapability> = entries.associateBy { it.serviceId }

    fun lookup(id: ServiceId): ServiceCapability? = byId[id]
    fun isAvailable(id: ServiceId): Boolean = byId[id]?.state == CapabilityState.AVAILABLE
}

data class ServiceRequest(
    val requestId: Long,
    val serviceId: ServiceId,
    val sessionGeneration: Int,
    val usesDialog: Boolean = false,
)

fun interface ServiceObserver<T> {
    fun onEvent(event: T)
}

interface SubscriptionHandle : Closeable {
    val observerId: Long
    val isClosed: Boolean
    override fun close()
}

interface CancellationToken {
    val isCancelled: Boolean
    val reason: CancelReason
    fun onCancel(listener: (CancelReason) -> Unit): Closeable
}

/**
 * Persisted operation record for restart reconciliation.
 * Reconciliation NEVER auto-reissues prompts, purchases, or shares.
 */
enum class PersistedOpKind(val code: Int) {
    SAFE_READ(0),
    PERMISSION_PROMPT(1),
    PURCHASE(2),
    SHARE(3),
    WORK_JOB(4),
}

enum class ReconcileDecision(val code: Int) {
    KEEP_QUERYABLE(0),
    MARK_INTERRUPTED_NO_REISSUE(1),
    RESUME_IDEMPOTENT_JOB(2),
}

data class PersistedOp(
    val requestId: Long,
    val serviceId: ServiceId,
    val kind: PersistedOpKind,
    val priorState: TerminalState,
)

data class ReconcileOutcome(
    val requestId: Long,
    val serviceId: ServiceId,
    val decision: ReconcileDecision,
    val error: ServiceError,
    val autoReissued: Boolean = false,
)

object OpReconciler {
    fun reconcile(op: PersistedOp): ReconcileOutcome {
        if (op.priorState != TerminalState.PENDING) {
            return ReconcileOutcome(
                op.requestId, op.serviceId,
                ReconcileDecision.KEEP_QUERYABLE, ServiceError.OK, autoReissued = false,
            )
        }
        return when (op.kind) {
            PersistedOpKind.PERMISSION_PROMPT,
            PersistedOpKind.PURCHASE,
            PersistedOpKind.SHARE,
            -> ReconcileOutcome(
                op.requestId, op.serviceId,
                ReconcileDecision.MARK_INTERRUPTED_NO_REISSUE,
                ServiceError.LIFECYCLE_CANCELLED,
                autoReissued = false,
            )
            PersistedOpKind.WORK_JOB -> ReconcileOutcome(
                op.requestId, op.serviceId,
                ReconcileDecision.RESUME_IDEMPOTENT_JOB,
                ServiceError.OK,
                autoReissued = false,
            )
            PersistedOpKind.SAFE_READ -> ReconcileOutcome(
                op.requestId, op.serviceId,
                ReconcileDecision.KEEP_QUERYABLE,
                ServiceError.OK,
                autoReissued = false,
            )
        }
    }
}

interface HostServiceBackend : Closeable {
    val serviceId: ServiceId
    fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability
    override fun close()
}
