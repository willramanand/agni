package dev.agni.reference

import android.app.Activity
import android.os.Bundle
import android.widget.TextView

class MainActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val total = RefNative.nativeTotal(3L, 1499L)
        val transformed = String(RefNative.nativeTransform("agni ok".toByteArray(Charsets.UTF_8)), Charsets.UTF_8)
        val label = TextView(this).apply {
            text = "ref_total=$total ref_transform=$transformed"
        }
        setContentView(label)
    }
}
