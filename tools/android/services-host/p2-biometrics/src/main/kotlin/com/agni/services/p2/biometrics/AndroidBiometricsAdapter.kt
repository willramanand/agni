package com.agni.services.p2.biometrics

import android.content.Context
import androidx.biometric.BiometricManager
import androidx.biometric.BiometricPrompt
import androidx.core.content.ContextCompat
import androidx.fragment.app.FragmentActivity
import com.agni.services.core.CapabilityState
import com.agni.services.core.ServiceCapability
import com.agni.services.core.ServiceError
import com.agni.services.core.ServiceId
import com.agni.services.core.ServiceStatus

class AndroidBiometricsAdapter(
    private val appContext: Context,
    private val activity: FragmentActivity,
) : P2BiometricsBackend {
    override val serviceId = ServiceId.P2_BIOMETRICS
    private var activePrompt: BiometricPrompt? = null
    override var promptActive: Boolean = false
        private set

    override fun capabilities(apiLevel: Int, sessionGeneration: Int): ServiceCapability {
        val mgr = BiometricManager.from(appContext)
        val res = mgr.canAuthenticate(BiometricManager.Authenticators.BIOMETRIC_STRONG)
        val state = when (res) {
            BiometricManager.BIOMETRIC_SUCCESS -> CapabilityState.AVAILABLE
            BiometricManager.BIOMETRIC_ERROR_NO_HARDWARE -> CapabilityState.MISSING_HARDWARE
            BiometricManager.BIOMETRIC_ERROR_NONE_ENROLLED -> CapabilityState.SETTINGS_REQUIRED
            else -> CapabilityState.UNAVAILABLE
        }
        return ServiceCapability(serviceId, state, minApi = 28)
    }

    override fun beginPrompt(isForeground: Boolean, title: String, callback: (ServiceStatus) -> Unit): ServiceStatus {
        if (!isForeground) return ServiceStatus.err(ServiceError.LIFECYCLE_CANCELLED)
        if (title.isBlank()) return ServiceStatus.err(ServiceError.INVALID_ARGUMENT)
        if (promptActive) return ServiceStatus.err(ServiceError.RESOURCE_EXHAUSTED)
        val mgr = BiometricManager.from(appContext)
        when (mgr.canAuthenticate(BiometricManager.Authenticators.BIOMETRIC_STRONG)) {
            BiometricManager.BIOMETRIC_SUCCESS -> Unit
            BiometricManager.BIOMETRIC_ERROR_NO_HARDWARE,
            BiometricManager.BIOMETRIC_ERROR_HW_UNAVAILABLE,
            -> return ServiceStatus.err(ServiceError.UNAVAILABLE)
            BiometricManager.BIOMETRIC_ERROR_NONE_ENROLLED -> return ServiceStatus.err(ServiceError.SETTINGS_REQUIRED)
            else -> return ServiceStatus.err(ServiceError.PROVIDER_FAILURE)
        }
        val executor = ContextCompat.getMainExecutor(appContext)
        val prompt = BiometricPrompt(
            activity,
            executor,
            object : BiometricPrompt.AuthenticationCallback() {
                override fun onAuthenticationSucceeded(result: BiometricPrompt.AuthenticationResult) {
                    promptActive = false
                    activePrompt = null
                    callback(ServiceStatus.OK)
                }

                override fun onAuthenticationError(errorCode: Int, errString: CharSequence) {
                    promptActive = false
                    activePrompt = null
                    val err = when (errorCode) {
                        BiometricPrompt.ERROR_USER_CANCELED,
                        BiometricPrompt.ERROR_NEGATIVE_BUTTON,
                        -> ServiceError.USER_CANCELLED
                        BiometricPrompt.ERROR_CANCELED -> ServiceError.LIFECYCLE_CANCELLED
                        BiometricPrompt.ERROR_NO_BIOMETRICS -> ServiceError.SETTINGS_REQUIRED
                        BiometricPrompt.ERROR_HW_NOT_PRESENT,
                        BiometricPrompt.ERROR_HW_UNAVAILABLE,
                        -> ServiceError.UNAVAILABLE
                        BiometricPrompt.ERROR_LOCKOUT,
                        BiometricPrompt.ERROR_LOCKOUT_PERMANENT,
                        -> ServiceError.RESOURCE_EXHAUSTED
                        else -> ServiceError.PROVIDER_FAILURE
                    }
                    // Classifies purely by numeric errorCode, NEVER localized errString.
                    callback(ServiceStatus.err(err, errorCode))
                }
            },
        )
        val info = BiometricPrompt.PromptInfo.Builder()
            .setTitle(title)
            .setNegativeButtonText("Cancel")
            .build()
        promptActive = true
        activePrompt = prompt
        prompt.authenticate(info)
        return ServiceStatus.OK
    }

    override fun cancelPrompt() {
        activePrompt?.cancelAuthentication()
        activePrompt = null
        promptActive = false
    }

    override fun close() = cancelPrompt()
}
