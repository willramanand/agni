package com.agni.services.p4.billing

import com.agni.services.core.CapabilityState
import com.agni.services.core.HostServiceBackend
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

enum class PurchaseState(val code: Int) { UNSPECIFIED(0), PENDING(1), PURCHASED(2), CANCELLED(3) }

data class PurchaseRecord(
    val purchaseToken: String,
    val productId: String,
    val state: PurchaseState,
    val acknowledged: Boolean,
    val entitlementVerified: Boolean,
)

/** Application-owned server/local entitlement verification hook (never trusted implicitly). */
fun interface EntitlementVerifier {
    fun verify(purchaseToken: String, productId: String): Boolean
}

interface P4BillingBackend : HostServiceBackend {
    val testModeOnly: Boolean
    fun canLaunchPurchase(isProductionSku: Boolean): ServiceStatus
    fun reconcilePurchase(purchaseToken: String, productId: String, state: PurchaseState): ServiceStatus
    fun isEntitled(productId: String): Boolean
}

class FakeBillingBackend(
    override val testModeOnly: Boolean = true,
    private val verifier: EntitlementVerifier,
) : P4BillingBackend {
    override val serviceId = ServiceId.P4_BILLING
    private val records = linkedMapOf<String, PurchaseRecord>()
    var replayedCount: Long = 0L
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int) =
        ServiceCapability(
            serviceId,
            if (testModeOnly) CapabilityState.TEST_ONLY else CapabilityState.AVAILABLE,
            minApi = 28,
        )

    override fun canLaunchPurchase(isProductionSku: Boolean): ServiceStatus {
        if (testModeOnly && isProductionSku) {
            return ServiceStatus.err(ServiceError.PERMISSION_DENIED, detail = "test_only_guard")
        }
        return ServiceStatus.OK
    }

    override fun reconcilePurchase(purchaseToken: String, productId: String, state: PurchaseState): ServiceStatus {
        if (purchaseToken.isBlank() || productId.isBlank()) {
            return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        }
        val prev = records[purchaseToken]
        if (prev != null && prev.state == PurchaseState.PURCHASED && state == PurchaseState.PURCHASED) {
            replayedCount++
            return ServiceStatus.OK
        }
        val verified = state == PurchaseState.PURCHASED && verifier.verify(purchaseToken, productId)
        records[purchaseToken] = PurchaseRecord(
            purchaseToken = purchaseToken,
            productId = productId,
            state = state,
            acknowledged = verified,
            entitlementVerified = verified,
        )
        return ServiceStatus.OK
    }

    override fun isEntitled(productId: String): Boolean =
        records.values.any { it.productId == productId && it.state == PurchaseState.PURCHASED && it.entitlementVerified }

    override fun close() = Unit
}
