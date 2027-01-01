package dev.agni.reference

internal object RefNative {
    init {
        System.loadLibrary("agni_ref_native")
    }

    external fun nativeTotal(quantity: Long, unitPriceCents: Long): Long
    external fun nativeTransform(utf8Bytes: ByteArray): ByteArray
}
