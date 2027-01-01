package com.agni.services.p3.work

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

enum class NetworkConstraint(val code: Int) { ANY(0), CONNECTED(1), UNMETERED(2) }
enum class WorkJobState(val code: Int) { ENQUEUED(0), RUNNING(1), SUCCEEDED(2), FAILED(3), CANCELLED(4) }

data class WorkDescriptor(
    val schemaVersion: Int = SCHEMA_VERSION,
    val idempotencyKey: String,
    val workerTag: String,
    val networkConstraint: NetworkConstraint = NetworkConstraint.ANY,
    val maxRetries: Int = 3,
    val payload: Map<String, String> = emptyMap(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

interface P3WorkManagerBackend : HostServiceBackend {
    fun enqueueUnique(descriptor: WorkDescriptor): ServiceStatus
    fun stateOf(idempotencyKey: String): WorkJobState?
    fun cancel(idempotencyKey: String): Boolean
}

class FakeWorkManagerBackend : P3WorkManagerBackend {
    override val serviceId = ServiceId.P3_WORKMANAGER

    private class Entry(val descriptor: WorkDescriptor, var state: WorkJobState, var attempts: Int = 0)
    private val jobs = linkedMapOf<String, Entry>()
    private val completedKeys = mutableSetOf<String>()

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun enqueueUnique(descriptor: WorkDescriptor): ServiceStatus {
        if (descriptor.schemaVersion != WorkDescriptor.SCHEMA_VERSION) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT, descriptor.schemaVersion, "schema_version")
        }
        if (descriptor.idempotencyKey.isBlank() || descriptor.workerTag.isBlank() || descriptor.maxRetries <= 0) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        if (descriptor.idempotencyKey in jobs) {
            // Idempotent across retries and process death.
            return ServiceStatus.OK
        }
        jobs[descriptor.idempotencyKey] = Entry(descriptor, WorkJobState.ENQUEUED)
        return ServiceStatus.OK
    }

    fun runAttemptForTest(key: String, connected: Boolean, metered: Boolean, succeed: Boolean): ServiceStatus {
        val entry = jobs[key] ?: return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (entry.state == WorkJobState.SUCCEEDED || key in completedKeys) return ServiceStatus.OK
        if (entry.state == WorkJobState.CANCELLED || entry.state == WorkJobState.FAILED) {
            return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        }
        when (entry.descriptor.networkConstraint) {
            NetworkConstraint.CONNECTED -> if (!connected) return ServiceStatus.err(ServiceError.UNAVAILABLE)
            NetworkConstraint.UNMETERED -> if (!connected || metered) return ServiceStatus.err(ServiceError.UNAVAILABLE)
            NetworkConstraint.ANY -> Unit
        }
        entry.attempts++
        if (succeed) {
            entry.state = WorkJobState.SUCCEEDED
            completedKeys.add(key)
            return ServiceStatus.OK
        }
        if (entry.attempts >= entry.descriptor.maxRetries) {
            entry.state = WorkJobState.FAILED
            return ServiceStatus.err(ServiceError.PROVIDER_FAILURE, detail = "max_retries")
        }
        entry.state = WorkJobState.ENQUEUED
        return ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "retry_scheduled")
    }

    override fun stateOf(idempotencyKey: String): WorkJobState? = jobs[idempotencyKey]?.state

    override fun cancel(idempotencyKey: String): Boolean {
        val entry = jobs[idempotencyKey] ?: return false
        if (entry.state == WorkJobState.SUCCEEDED) return false
        entry.state = WorkJobState.CANCELLED
        return true
    }

    override fun close() = Unit
}
