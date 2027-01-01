package dev.agni.sample.lib

import dev.agni.sample.AgniNative

/**
 * Public AAR entrypoint consumed by both kotlin-sample :app and external
 * Android apps (aar-consumer) with ZERO Agni installation.
 */
object AgniSampleLib {
    fun checkedTotal(quantity: Long, priceCents: Long): Result<Long> =
        runCatching {
            AgniNative.ensureLoaded()
            AgniNative.nativeTotal(quantity, priceCents)
        }

    fun checkedTransform(input: String): Result<String> =
        runCatching {
            AgniNative.ensureLoaded()
            AgniNative.nativeTransform(input)
        }
}
