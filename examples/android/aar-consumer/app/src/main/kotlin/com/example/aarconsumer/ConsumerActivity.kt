package com.example.aarconsumer

import android.app.Activity
import android.os.Bundle
import android.widget.TextView
import dev.agni.sample.lib.AgniSampleLib

/**
 * Independent release-minified AAR consumer.
 * Builds and runs with ZERO Agni compiler, NDK, or plugin installed.
 */
class ConsumerActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val total = AgniSampleLib.checkedTotal(7L, 199L)
        val view = TextView(this)
        view.text = total.fold(
            onSuccess = { "AAR total: $it cents" },
            onFailure = { "AAR error: ${it.message}" },
        )
        setContentView(view)
    }
}
