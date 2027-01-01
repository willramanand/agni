package dev.agni.sample

import dev.agni.sample.lib.AgniSampleLib
import java.nio.charset.StandardCharsets
import java.util.concurrent.atomic.AtomicBoolean

sealed class TotalOutcome {
    data class Ok(val cents: Long) : TotalOutcome() {
        fun display(): String = "Total: $cents cents ($${cents / 100}.${"%02d".format(cents % 100)})"
    }

    data class InvalidInput(val reason: String) : TotalOutcome()
    data class Overflow(val message: String) : TotalOutcome()
    data class NativeError(val status: Int) : TotalOutcome()
}

sealed class TransformOutcome {
    data class Ok(val outputBytes: ByteArray, val outputText: String) : TransformOutcome()
    data object Cancelled : TransformOutcome()
    data class Error(val status: Int, val message: String) : TransformOutcome()
}

/**
 * Safe Kotlin facade delegating checked arithmetic and UTF-8 transform to Agni native code
 * via the bindgen-generated AgniNative object.
 */
object SampleCore {
    const val STATUS_OK = 0
    const val STATUS_INVALID = 1
    const val STATUS_OVERFLOW = 2
    const val STATUS_BUFFER_TOO_SMALL = 3
    const val STATUS_CANCELLED = 4

    fun computeTotal(quantityText: String, priceCentsText: String): TotalOutcome {
        val qty = quantityText.trim().toLongOrNull()
            ?: return TotalOutcome.InvalidInput("Quantity must be a whole number")
        val price = priceCentsText.trim().toLongOrNull()
            ?: return TotalOutcome.InvalidInput("Price in cents must be a whole number")
        return AgniSampleLib.checkedTotal(qty, price).fold(
            onSuccess = { TotalOutcome.Ok(it) },
            onFailure = { err ->
                when (err) {
                    is IllegalArgumentException -> TotalOutcome.InvalidInput(err.message ?: "Invalid input")
                    is ArithmeticException -> TotalOutcome.Overflow(err.message ?: "Arithmetic overflow")
                    else -> TotalOutcome.NativeError(-1)
                }
            },
        )
    }

    fun transformUtf8(input: String, cancelled: AtomicBoolean): TransformOutcome {
        if (cancelled.get()) return TransformOutcome.Cancelled
        return AgniSampleLib.checkedTransform(input).fold(
            onSuccess = { outText ->
                if (cancelled.get()) {
                    TransformOutcome.Cancelled
                } else {
                    TransformOutcome.Ok(outText.toByteArray(StandardCharsets.UTF_8), outText)
                }
            },
            onFailure = { err ->
                if (cancelled.get()) {
                    TransformOutcome.Cancelled
                } else {
                    TransformOutcome.Error(-1, err.message ?: "Native transform failed")
                }
            },
        )
    }

    fun transformBytes(raw: ByteArray, cancelled: AtomicBoolean): TransformOutcome =
        transformUtf8(String(raw, StandardCharsets.UTF_8), cancelled)
}
