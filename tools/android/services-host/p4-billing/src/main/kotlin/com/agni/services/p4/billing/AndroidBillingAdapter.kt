package com.agni.services.p4.billing

import android.content.Context
import com.android.billingclient.api.AcknowledgePurchaseParams
import com.android.billingclient.api.BillingClient
import com.android.billingclient.api.PendingPurchasesParams
import com.android.billingclient.api.Purchase
import com.android.billingclient.api.PurchasesUpdatedListener
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

/**
 * Play Billing Client test/sandbox adapter.
 * Defaults to `testModeOnly = true` (rejects production SKU mutations).
 * Reconciles purchases through app-owned `EntitlementVerifier` and NEVER auto-reissues.
 */
class AndroidBillingAdapter(
    appContext: Context,
    override val testModeOnly: Boolean = true,
    private val verifier: EntitlementVerifier,
) : P4BillingBackend {
    override val serviceId = ServiceId.P4_BILLING
    private val verifiedProducts = mutableSetOf<String>()
    private val seenTokens = mutableSetOf<String>()

    private val listener = PurchasesUpdatedListener { billingResult, purchases ->
        if (billingResult.responseCode == BillingClient.BillingResponseCode.OK && purchases != null) {
            purchases.forEach { handlePurchase(it) }
        }
    }

    private val client: BillingClient = BillingClient.newBuilder(appContext)
        .setListener(listener)
        .enablePendingPurchases(
            PendingPurchasesParams.newBuilder().enableOneTimeProducts().build(),
        )
        .build()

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
        return if (client.isReady) {
            ServiceStatus.OK
        } else {
            ServiceStatus.err(ServiceError.UNAVAILABLE, detail = "billing_not_ready")
        }
    }

    override fun reconcilePurchase(purchaseToken: String, productId: String, state: PurchaseState): ServiceStatus {
        if (purchaseToken.isBlank() || productId.isBlank()) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (purchaseToken in seenTokens && state == PurchaseState.PURCHASED) {
            return ServiceStatus.OK
        }
        if (state == PurchaseState.PURCHASED && verifier.verify(purchaseToken, productId)) {
            seenTokens.add(purchaseToken)
            verifiedProducts.add(productId)
            if (client.isReady) {
                val params = AcknowledgePurchaseParams.newBuilder()
                    .setPurchaseToken(purchaseToken)
                    .build()
                client.acknowledgePurchase(params) {}
            }
        }
        return ServiceStatus.OK
    }

    private fun handlePurchase(p: Purchase) {
        val state = when (p.purchaseState) {
            Purchase.PurchaseState.PURCHASED -> PurchaseState.PURCHASED
            Purchase.PurchaseState.PENDING -> PurchaseState.PENDING
            else -> PurchaseState.UNSPECIFIED
        }
        p.products.forEach { productId -> reconcilePurchase(p.purchaseToken, productId, state) }
    }

    override fun isEntitled(productId: String): Boolean = productId in verifiedProducts

    override fun close() {
        client.endConnection()
    }
}
