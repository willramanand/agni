package dev.agni.sample

import android.os.Bundle

/**
 * Pure Kotlin state container persisted across rotation, recreation, and process death.
 * Stores ONLY plain primitives and Strings — never native pointers or JNI handles.
 */
data class SampleState(
    val quantityInput: String = "3",
    val priceCentsInput: String = "499",
    val totalResultText: String = "",
    val transformInput: String = "hello e\u0301 \uD83D\uDE80",
    val transformOutput: String = "",
    val transformStatus: String = "idle",
    val onCreateCount: Int = 0,
    val onStartCount: Int = 0,
    val onResumeCount: Int = 0,
    val onPauseCount: Int = 0,
    val onStopCount: Int = 0,
    val onDestroyCount: Int = 0,
    val onConfigChangeCount: Int = 0,
) {
    fun writeToBundle(out: Bundle) {
        out.putString(KEY_QTY, quantityInput)
        out.putString(KEY_PRICE, priceCentsInput)
        out.putString(KEY_TOTAL, totalResultText)
        out.putString(KEY_XFORM_IN, transformInput)
        out.putString(KEY_XFORM_OUT, transformOutput)
        out.putString(KEY_XFORM_STATUS, transformStatus)
        out.putInt(KEY_ON_CREATE, onCreateCount)
        out.putInt(KEY_ON_START, onStartCount)
        out.putInt(KEY_ON_RESUME, onResumeCount)
        out.putInt(KEY_ON_PAUSE, onPauseCount)
        out.putInt(KEY_ON_STOP, onStopCount)
        out.putInt(KEY_ON_DESTROY, onDestroyCount)
        out.putInt(KEY_ON_CONFIG, onConfigChangeCount)
    }

    companion object {
        const val KEY_QTY = "qty"
        const val KEY_PRICE = "price"
        const val KEY_TOTAL = "total"
        const val KEY_XFORM_IN = "xform_in"
        const val KEY_XFORM_OUT = "xform_out"
        const val KEY_XFORM_STATUS = "xform_status"
        const val KEY_ON_CREATE = "cnt_create"
        const val KEY_ON_START = "cnt_start"
        const val KEY_ON_RESUME = "cnt_resume"
        const val KEY_ON_PAUSE = "cnt_pause"
        const val KEY_ON_STOP = "cnt_stop"
        const val KEY_ON_DESTROY = "cnt_destroy"
        const val KEY_ON_CONFIG = "cnt_config"

        fun readFromBundle(saved: Bundle?): SampleState {
            if (saved == null) return SampleState()
            return SampleState(
                quantityInput = saved.getString(KEY_QTY, "3"),
                priceCentsInput = saved.getString(KEY_PRICE, "499"),
                totalResultText = saved.getString(KEY_TOTAL, ""),
                transformInput = saved.getString(KEY_XFORM_IN, "hello e\u0301 \uD83D\uDE80"),
                transformOutput = saved.getString(KEY_XFORM_OUT, ""),
                transformStatus = saved.getString(KEY_XFORM_STATUS, "idle"),
                onCreateCount = saved.getInt(KEY_ON_CREATE, 0),
                onStartCount = saved.getInt(KEY_ON_START, 0),
                onResumeCount = saved.getInt(KEY_ON_RESUME, 0),
                onPauseCount = saved.getInt(KEY_ON_PAUSE, 0),
                onStopCount = saved.getInt(KEY_ON_STOP, 0),
                onDestroyCount = saved.getInt(KEY_ON_DESTROY, 0),
                onConfigChangeCount = saved.getInt(KEY_ON_CONFIG, 0),
            )
        }
    }
}
