package dev.agni.sample

import android.app.Activity
import android.content.res.Configuration
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * First user-visible milestone sample app for Agni Android:
 * - Checked quantity * price-in-cents calculator calling Agni `agni_total`
 * - Cancellable background string transform calling Agni `agni_transform` (emoji/combining/NUL)
 * - Live lifecycle counters
 * - Full rotation, recreation, and process-death state preservation
 */
class MainActivity : Activity() {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val workerExecutor = Executors.newSingleThreadExecutor()
    private val activeRequestId = AtomicLong(0)
    private var activeCancelFlag: AtomicBoolean? = null

    private var state = SampleState()

    private lateinit var qtyInput: EditText
    private lateinit var priceInput: EditText
    private lateinit var totalResultView: TextView
    private lateinit var xformInput: EditText
    private lateinit var xformResultView: TextView
    private lateinit var xformStatusView: TextView
    private lateinit var lifecycleView: TextView

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        state = SampleState.readFromBundle(savedInstanceState)
        state = state.copy(onCreateCount = state.onCreateCount + 1)
        buildUi()
        renderState()
    }

    override fun onStart() {
        super.onStart()
        state = state.copy(onStartCount = state.onStartCount + 1)
        renderLifecycle()
    }

    override fun onResume() {
        super.onResume()
        state = state.copy(onResumeCount = state.onResumeCount + 1)
        renderLifecycle()
    }

    override fun onPause() {
        state = state.copy(onPauseCount = state.onPauseCount + 1)
        renderLifecycle()
        super.onPause()
    }

    override fun onStop() {
        state = state.copy(onStopCount = state.onStopCount + 1)
        renderLifecycle()
        super.onStop()
    }

    override fun onDestroy() {
        cancelActiveTransform()
        state = state.copy(onDestroyCount = state.onDestroyCount + 1)
        workerExecutor.shutdownNow()
        super.onDestroy()
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        state = state.copy(onConfigChangeCount = state.onConfigChangeCount + 1)
        renderLifecycle()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        syncInputsToState()
        state.writeToBundle(outState)
        super.onSaveInstanceState(outState)
    }

    private fun buildUi() {
        val scroll = ScrollView(this)
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(32, 32, 32, 32)
        }

        val header = TextView(this).apply {
            text = "Agni Kotlin Sample"
            textSize = 22f
        }
        root.addView(header)

        qtyInput = EditText(this).apply {
            hint = "Quantity"
            inputType = InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_FLAG_SIGNED
        }
        priceInput = EditText(this).apply {
            hint = "Price (cents)"
            inputType = InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_FLAG_SIGNED
        }
        val calcBtn = Button(this).apply {
            text = "Compute Total (agni_total)"
            setOnClickListener { onComputeTotal() }
        }
        totalResultView = TextView(this).apply {
            textSize = 16f
        }

        xformInput = EditText(this).apply {
            hint = "Text to transform (UTF-8 / emoji / combining / NUL)"
        }
        val xformBtn = Button(this).apply {
            text = "Transform Async (agni_transform)"
            setOnClickListener { onRunTransform(xformInput.text.toString()) }
        }
        val presetBtn = Button(this).apply {
            text = "Run Emoji + Combining + NUL Preset"
            setOnClickListener {
                val preset = "a\u0000e\u0301\uD83D\uDE80z"
                xformInput.setText(preset)
                onRunTransform(preset)
            }
        }
        val cancelBtn = Button(this).apply {
            text = "Cancel Transform"
            setOnClickListener {
                cancelActiveTransform()
                state = state.copy(transformStatus = "cancelled")
                renderTransform()
            }
        }
        xformStatusView = TextView(this)
        xformResultView = TextView(this).apply {
            textSize = 15f
        }
        lifecycleView = TextView(this).apply {
            textSize = 13f
        }

        root.addView(qtyInput)
        root.addView(priceInput)
        root.addView(calcBtn)
        root.addView(totalResultView)
        root.addView(xformInput)
        root.addView(xformBtn)
        root.addView(presetBtn)
        root.addView(cancelBtn)
        root.addView(xformStatusView)
        root.addView(xformResultView)
        root.addView(lifecycleView)
        scroll.addView(root)
        setContentView(scroll)
    }

    private fun syncInputsToState() {
        if (::qtyInput.isInitialized) {
            state = state.copy(
                quantityInput = qtyInput.text.toString(),
                priceCentsInput = priceInput.text.toString(),
                transformInput = xformInput.text.toString(),
            )
        }
    }

    private fun onComputeTotal() {
        syncInputsToState()
        val msg = when (val res = SampleCore.computeTotal(state.quantityInput, state.priceCentsInput)) {
            is TotalOutcome.Ok -> res.display()
            is TotalOutcome.InvalidInput -> "Error (invalid): ${res.reason}"
            is TotalOutcome.Overflow -> "Error (overflow): ${res.message}"
            is TotalOutcome.NativeError -> "Error (native status=${res.status})"
        }
        state = state.copy(totalResultText = msg)
        totalResultView.text = msg
    }

    private fun onRunTransform(input: String) {
        cancelActiveTransform()
        val reqId = activeRequestId.incrementAndGet()
        val flag = AtomicBoolean(false)
        activeCancelFlag = flag
        state = state.copy(transformInput = input, transformStatus = "running")
        renderTransform()

        workerExecutor.execute {
            val outcome = SampleCore.transformUtf8(input, flag)
            mainHandler.post {
                if (activeRequestId.get() != reqId) return@post
                state = when (outcome) {
                    is TransformOutcome.Ok -> state.copy(
                        transformOutput = outcome.outputText.replace("\u0000", "\\0"),
                        transformStatus = "completed (${outcome.outputBytes.size} bytes)",
                    )
                    is TransformOutcome.Cancelled -> state.copy(transformStatus = "cancelled")
                    is TransformOutcome.Error -> state.copy(transformStatus = "error: ${outcome.message}")
                }
                renderTransform()
            }
        }
    }

    private fun cancelActiveTransform() {
        activeCancelFlag?.set(true)
        activeRequestId.incrementAndGet()
    }

    private fun renderState() {
        qtyInput.setText(state.quantityInput)
        priceInput.setText(state.priceCentsInput)
        totalResultView.text = state.totalResultText
        xformInput.setText(state.transformInput)
        renderTransform()
        renderLifecycle()
    }

    private fun renderTransform() {
        if (::xformStatusView.isInitialized) {
            xformStatusView.text = "Transform status: ${state.transformStatus}"
            xformResultView.text = "Output: ${state.transformOutput}"
        }
    }

    private fun renderLifecycle() {
        if (::lifecycleView.isInitialized) {
            lifecycleView.text =
                "Lifecycle: create=${state.onCreateCount} start=${state.onStartCount} " +
                "resume=${state.onResumeCount} pause=${state.onPauseCount} " +
                "stop=${state.onStopCount} destroy=${state.onDestroyCount} " +
                "config=${state.onConfigChangeCount}"
        }
    }
}
