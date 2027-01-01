package com.agni.services.p3.work

import android.content.Context
import androidx.work.BackoffPolicy
import androidx.work.Constraints
import androidx.work.Data
import androidx.work.ExistingWorkPolicy
import androidx.work.ListenableWorker
import androidx.work.NetworkType
import androidx.work.OneTimeWorkRequestBuilder
import androidx.work.WorkInfo
import androidx.work.WorkManager
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus
import java.util.concurrent.TimeUnit

class AndroidWorkManagerAdapter(
    private val appContext: Context,
    private val workerClass: Class<out ListenableWorker>,
) : P3WorkManagerBackend {
    override val serviceId = ServiceId.P3_WORKMANAGER

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(serviceId, CapabilityState.AVAILABLE, minApi = 28)

    override fun enqueueUnique(descriptor: WorkDescriptor): ServiceStatus {
        if (descriptor.schemaVersion != WorkDescriptor.SCHEMA_VERSION ||
            descriptor.idempotencyKey.isBlank() || descriptor.workerTag.isBlank()
        ) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        val netType = when (descriptor.networkConstraint) {
            NetworkConstraint.ANY -> NetworkType.NOT_REQUIRED
            NetworkConstraint.CONNECTED -> NetworkType.CONNECTED
            NetworkConstraint.UNMETERED -> NetworkType.UNMETERED
        }
        val constraints = Constraints.Builder().setRequiredNetworkType(netType).build()
        val dataBuilder = Data.Builder()
            .putInt("agni_work_schema", descriptor.schemaVersion)
            .putString("agni_idempotency_key", descriptor.idempotencyKey)
            .putInt("agni_max_retries", descriptor.maxRetries)
        descriptor.payload.forEach { (k, v) -> dataBuilder.putString(k, v) }
        val request = OneTimeWorkRequestBuilder<ListenableWorker>()
            .setConstraints(constraints)
            .setInputData(dataBuilder.build())
            .addTag(descriptor.workerTag)
            .setBackoffCriteria(BackoffPolicy.EXPONENTIAL, 15, TimeUnit.SECONDS)
            .build()
        // Note: concrete ListenableWorker subclass constructed via caller factory in app module.
        val concrete = androidx.work.OneTimeWorkRequest.Builder(workerClass)
            .setConstraints(constraints)
            .setInputData(request.workSpec.input)
            .addTag(descriptor.workerTag)
            .setBackoffCriteria(BackoffPolicy.EXPONENTIAL, 15, TimeUnit.SECONDS)
            .build()
        WorkManager.getInstance(appContext)
            .enqueueUniqueWork(descriptor.idempotencyKey, ExistingWorkPolicy.KEEP, concrete)
        return ServiceStatus.OK
    }

    override fun stateOf(idempotencyKey: String): WorkJobState? {
        val infos = WorkManager.getInstance(appContext).getWorkInfosForUniqueWork(idempotencyKey).get()
        val info = infos.firstOrNull() ?: return null
        return when (info.state) {
            WorkInfo.State.ENQUEUED, WorkInfo.State.BLOCKED -> WorkJobState.ENQUEUED
            WorkInfo.State.RUNNING -> WorkJobState.RUNNING
            WorkInfo.State.SUCCEEDED -> WorkJobState.SUCCEEDED
            WorkInfo.State.FAILED -> WorkJobState.FAILED
            WorkInfo.State.CANCELLED -> WorkJobState.CANCELLED
        }
    }

    override fun cancel(idempotencyKey: String): Boolean {
        WorkManager.getInstance(appContext).cancelUniqueWork(idempotencyKey)
        return true
    }

    override fun close() = Unit
}
