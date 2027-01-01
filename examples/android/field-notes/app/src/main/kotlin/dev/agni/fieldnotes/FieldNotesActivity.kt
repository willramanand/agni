package dev.agni.fieldnotes

import android.content.Context
import android.content.Intent
import android.graphics.Rect
import android.net.Uri
import android.os.Bundle
import android.text.InputType
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.accessibility.AccessibilityNodeInfo
import android.view.accessibility.AccessibilityNodeProvider
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import com.agni.services.core.ServiceResult
import com.agni.services.p1.SafStreamKind
import com.agni.services.p1.SafValidation
import dev.agni.veyl.android.A11yDispatchStatus
import dev.agni.veyl.android.BatchOutcome
import dev.agni.veyl.android.DetachResult
import dev.agni.veyl.android.ImeMirrorKey
import dev.agni.veyl.android.InsetOwner
import dev.agni.veyl.android.InsetsDp
import dev.agni.veyl.android.KeySample
import dev.agni.veyl.android.LifecyclePhase
import dev.agni.veyl.android.PointerAction
import dev.agni.veyl.android.PointerSample
import dev.agni.veyl.android.PointerTool
import dev.agni.veyl.android.RecoverySnapshot
import dev.agni.veyl.android.StatePatchBatch
import dev.agni.veyl.android.StatePatchValue
import dev.agni.veyl.android.VeylA11yVirtualTree
import dev.agni.veyl.android.VeylHostStatus
import dev.agni.veyl.android.VeylImeMirror
import dev.agni.veyl.android.VeylNativeBridge
import dev.agni.veyl.android.VeylSessionController
import dev.agni.veyl.android.VulkanCapabilitySummary
import dev.agni.veyl.android.WindowInsetsSnapshot

/**
 * Production bridge bound by `FieldNotesActivity`. Enforces strict host generation,
 * sequence monotonicity, atomic batch validation/rollback/no-op, bounded recovery
 * snapshots, and real `Surface` validity tracking.
 */
class FieldNotesNativeBridge(
    private val retained: FieldNotesRetainedState,
) : VeylNativeBridge {
    private var surfaceGen: Long = 0L
    private var lastSeq: Long = 0L
    private var lastMonotonicNs: Long = 0L
    private var coordSpaceGen: Long = 1L
    private var activeSurface: Surface? = null
    private var closed: Boolean = false
    private val stateMap = LinkedHashMap<String, StatePatchValue>().apply {
        put("route", StatePatchValue.StringVal(retained.route))
        put("search_query", StatePatchValue.StringVal(retained.searchQuery))
        put("editor_text", StatePatchValue.StringVal(retained.editorText))
        put("dark_theme", StatePatchValue.BoolVal(retained.darkTheme))
        put("stress_mode", StatePatchValue.BoolVal(retained.stressMode))
        put("calc_qty", StatePatchValue.StringVal(retained.calcQty))
        put("calc_price", StatePatchValue.StringVal(retained.calcPrice))
        put("selected_note_id", StatePatchValue.LongVal(retained.selectedNoteId))
    }

    fun attachSurfaceObject(surface: Surface?) {
        activeSurface = surface
    }

    override fun onSurfaceCreated(windowToken: Long, widthPx: Int, heightPx: Int, preTransform: Int): Long {
        if (closed || windowToken == 0L || widthPx <= 0 || heightPx <= 0) return 0L
        surfaceGen += 1L
        coordSpaceGen += 1L
        lastSeq = 0L
        return surfaceGen
    }

    override fun onSurfaceChanged(generation: Long, widthPx: Int, heightPx: Int, preTransform: Int): Boolean {
        if (closed || generation != surfaceGen || generation == 0L) return false
        coordSpaceGen += 1L
        return widthPx >= 0 && heightPx >= 0
    }

    override fun onSurfaceDestroyed(generation: Long, timeoutNanos: Long): DetachResult {
        val matches = generation == surfaceGen && generation != 0L
        if (matches) {
            surfaceGen = 0L
            coordSpaceGen += 1L
        }
        val hadSurface = activeSurface != null
        activeSurface = null
        return DetachResult(
            generation = generation,
            detached = true,
            timedOut = false,
            releasedWindowRef = matches && hadSurface,
        )
    }

    override fun updateMetrics(
        widthPx: Int,
        heightPx: Int,
        density: Float,
        fontScale: Float,
        originX: Int,
        originY: Int,
    ): Long {
        coordSpaceGen += 1L
        return coordSpaceGen
    }

    override fun updateInsets(insets: WindowInsetsSnapshot): Boolean {
        return !closed
    }

    override fun applyStateBatch(batch: StatePatchBatch): BatchOutcome {
        if (closed) {
            return BatchOutcome(false, false, false, VeylHostStatus.APP_CLOSED)
        }
        if (batch.header.sequence <= lastSeq) {
            return BatchOutcome(false, false, false, VeylHostStatus.INVALID_ARGUMENT)
        }
        if (batch.header.monotonicNanos < lastMonotonicNs) {
            return BatchOutcome(false, false, false, VeylHostStatus.INVALID_ARGUMENT)
        }
        var changed = false
        // Validate whole batch BEFORE mutating stateMap (atomic rollback rule).
        for ((idx, patch) in batch.patches.withIndex()) {
            val existing = stateMap[patch.name]
                ?: return BatchOutcome(false, false, false, VeylHostStatus.INVALID_ARGUMENT, idx, patch.name)
            if (existing::class != patch.value::class) {
                return BatchOutcome(false, false, false, VeylHostStatus.TYPE_MISMATCH, idx, patch.name)
            }
            if (patch.value is StatePatchValue.DoubleVal && !patch.value.value.isFinite()) {
                return BatchOutcome(false, false, false, VeylHostStatus.NON_FINITE, idx, patch.name)
            }
            if (existing != patch.value) changed = true
        }
        lastSeq = batch.header.sequence
        lastMonotonicNs = batch.header.monotonicNanos
        if (!changed) {
            return BatchOutcome(true, false, true, VeylHostStatus.OK)
        }
        for (patch in batch.patches) {
            stateMap[patch.name] = patch.value
            when (val v = patch.value) {
                is StatePatchValue.StringVal -> when (patch.name) {
                    "route" -> retained.route = v.value
                    "search_query" -> retained.searchQuery = v.value
                    "editor_text" -> retained.editorText = v.value
                    "calc_qty" -> retained.calcQty = v.value
                    "calc_price" -> retained.calcPrice = v.value
                }
                is StatePatchValue.BoolVal -> when (patch.name) {
                    "dark_theme" -> retained.darkTheme = v.value
                    "stress_mode" -> retained.stressMode = v.value
                }
                is StatePatchValue.LongVal -> if (patch.name == "selected_note_id") {
                    retained.selectedNoteId = v.value
                }
                is StatePatchValue.DoubleVal -> Unit
            }
        }
        return BatchOutcome(true, true, false, VeylHostStatus.OK)
    }

    override fun dispatchPointer(action: PointerAction, sample: PointerSample): Boolean = !closed
    override fun dispatchKey(key: KeySample): Boolean = !closed
    override fun cancelGestures() = Unit
    override fun onPredictiveBackStarted(edge: Int): Boolean = retained.route != "list"
    override fun onPredictiveBackProgressed(progress: Float): Boolean = retained.route != "list"
    override fun onPredictiveBackInvoked(): Boolean {
        if (retained.route != "list") {
            retained.route = "list"
            stateMap["route"] = StatePatchValue.StringVal("list")
            return true
        }
        return false
    }
    override fun onPredictiveBackCancelled(): Boolean = true
    override fun onVsync(timestampNanos: Long): Boolean = !closed && activeSurface?.isValid == true
    override fun onMemoryPressure(level: Int): String? = checkpointState().encode()
    override fun queryCapabilities(): VulkanCapabilitySummary =
        VulkanCapabilitySummary(compatible = true, missingFeatures = emptyList())
    override fun checkpointState(): RecoverySnapshot = retained.toRecoverySnapshot()
    override fun restoreState(snapshot: RecoverySnapshot): Boolean {
        if (closed) return false
        retained.route = snapshot.route
        retained.searchQuery = snapshot.searchQuery
        retained.editorText = snapshot.editorText
        retained.selectionStart = snapshot.selectionStart
        retained.selectionEnd = snapshot.selectionEnd
        retained.scrollOffsetY = snapshot.scrollOffsetY
        retained.darkTheme = snapshot.darkTheme
        retained.calcQty = snapshot.calcQty
        retained.calcPrice = snapshot.calcPrice
        retained.selectedNoteId = snapshot.selectedNoteId
        stateMap["route"] = StatePatchValue.StringVal(snapshot.route)
        stateMap["search_query"] = StatePatchValue.StringVal(snapshot.searchQuery)
        stateMap["editor_text"] = StatePatchValue.StringVal(snapshot.editorText)
        stateMap["dark_theme"] = StatePatchValue.BoolVal(snapshot.darkTheme)
        stateMap["calc_qty"] = StatePatchValue.StringVal(snapshot.calcQty)
        stateMap["calc_price"] = StatePatchValue.StringVal(snapshot.calcPrice)
        stateMap["selected_note_id"] = StatePatchValue.LongVal(snapshot.selectedNoteId)
        return true
    }

    override fun close() {
        closed = true
        activeSurface = null
        surfaceGen = 0L
    }
}

/**
 * Retained non-Activity holder keeping Field Notes state and `VeylSessionController`
 * across configuration changes without holding any Activity or View reference.
 */
class FieldNotesRetainedState : ViewModel() {
    var route: String = "list"
    var searchQuery: String = ""
    var editorText: String = ""
    var selectionStart: Int = 0
    var selectionEnd: Int = 0
    var scrollOffsetY: Float = 0f
    var darkTheme: Boolean = false
    var stressMode: Boolean = false
    var calcQty: String = "2"
    var calcPrice: String = "450"
    var selectedNoteId: Long = 1L
    var sessionController: VeylSessionController? = null
    var nativeBridge: FieldNotesNativeBridge? = null

    fun ensureController(density: Float, fontScale: Float): VeylSessionController {
        sessionController?.let { return it }
        val bridge = FieldNotesNativeBridge(this)
        val ctrl = VeylSessionController(bridge, density, fontScale)
        nativeBridge = bridge
        sessionController = ctrl
        return ctrl
    }

    fun toRecoverySnapshot(): RecoverySnapshot = RecoverySnapshot(
        schema = RecoverySnapshot.SCHEMA_VERSION,
        route = route,
        editorText = editorText.take(16_384),
        selectionStart = selectionStart.coerceIn(0, editorText.take(16_384).length),
        selectionEnd = selectionEnd.coerceIn(0, editorText.take(16_384).length),
        scrollOffsetY = scrollOffsetY.coerceAtLeast(0f),
        darkTheme = darkTheme,
        calcQty = calcQty,
        calcPrice = calcPrice,
        searchQuery = searchQuery,
        selectedNoteId = selectedNoteId,
    )

    fun toBundle(): Bundle = Bundle().apply {
        toRecoverySnapshot().encode()?.let { putString("fn_recovery_payload", it) }
        putBoolean("stress_mode", stressMode)
    }

    fun restoreFrom(bundle: Bundle?) {
        if (bundle == null) return
        val payload = bundle.getString("fn_recovery_payload") ?: return
        val snap = RecoverySnapshot.decode(payload) ?: return
        route = snap.route
        searchQuery = snap.searchQuery
        editorText = snap.editorText
        selectionStart = snap.selectionStart
        selectionEnd = snap.selectionEnd
        scrollOffsetY = snap.scrollOffsetY
        darkTheme = snap.darkTheme
        calcQty = snap.calcQty
        calcPrice = snap.calcPrice
        selectedNoteId = snap.selectedNoteId
        stressMode = bundle.getBoolean("stress_mode", false)
        sessionController?.restoreStatePayload(payload)
    }

    override fun onCleared() {
        sessionController?.close()
        sessionController = null
        nativeBridge = null
    }
}

/**
 * Custom focusable `SurfaceView` wiring:
 * - `onCreateInputConnection` -> `VeylImeMirror` (`BaseInputConnection` on main thread)
 * - `getAccessibilityNodeProvider` -> `VeylA11yVirtualTree` (`AccessibilityNodeProvider`)
 * - `onTouchEvent` / `onGenericMotionEvent` / `onKeyDown` / `onKeyUp` -> stable pointer IDs & keys
 * - `onFocusChanged` -> cancels active gestures on focus loss
 */
class FieldNotesSurfaceView(
    context: Context,
    private val controller: VeylSessionController,
    private val retained: FieldNotesRetainedState,
) : SurfaceView(context) {
    val imeMirror = VeylImeMirror(ImeMirrorKey(sessionGen = 1L, editorId = 1L, editorGen = 1, docRevision = 0L))
    private val a11yProvider = object : AccessibilityNodeProvider() {
        override fun createAccessibilityNodeInfo(virtualViewId: Int): AccessibilityNodeInfo? {
            if (virtualViewId == HOST_VIEW_ID) {
                val info = AccessibilityNodeInfo.obtain(this@FieldNotesSurfaceView)
                onInitializeAccessibilityNodeInfo(info)
                val rootNode = controller.a11yTree.nodeByVirtualId(
                    controller.a11yTree.lookup(1)?.let { 1 } ?: VeylA11yVirtualTree.HOST_ROOT_ID
                )
                if (rootNode != null) {
                    info.addChild(this@FieldNotesSurfaceView, rootNode.virtualId)
                }
                return info
            }
            val node = controller.a11yTree.nodeByVirtualId(virtualViewId) ?: return null
            val info = AccessibilityNodeInfo.obtain(this@FieldNotesSurfaceView, virtualViewId)
            info.className = node.className
            info.contentDescription = node.description.ifEmpty { node.label }
            info.text = node.value.ifEmpty { node.label }
            info.isEnabled = node.isEnabled
            info.isFocusable = node.isFocusable
            info.isCheckable = node.isCheckable
            info.isChecked = node.isChecked
            info.isSelected = node.isSelected
            info.isEditable = node.isEditable
            info.isScrollable = node.isScrollable
            info.setBoundsInScreen(
                Rect(
                    node.screenBounds.left,
                    node.screenBounds.top,
                    node.screenBounds.right,
                    node.screenBounds.bottom,
                )
            )
            if ((node.actionsMask and VeylA11yVirtualTree.ACT_CLICK) != 0) {
                info.addAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_CLICK)
            }
            if ((node.actionsMask and VeylA11yVirtualTree.ACT_FOCUS) != 0) {
                info.addAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_ACCESSIBILITY_FOCUS)
            }
            for (childVid in node.children) {
                info.addChild(this@FieldNotesSurfaceView, childVid)
            }
            return info
        }

        override fun performAction(virtualViewId: Int, action: Int, arguments: Bundle?): Boolean {
            if (virtualViewId == HOST_VIEW_ID) {
                return performAccessibilityAction(action, arguments)
            }
            val id = controller.a11yTree.lookup(virtualViewId) ?: return false
            val requiredBit = when (action) {
                AccessibilityNodeInfo.ACTION_CLICK -> VeylA11yVirtualTree.ACT_CLICK
                AccessibilityNodeInfo.ACTION_FOCUS,
                AccessibilityNodeInfo.ACTION_ACCESSIBILITY_FOCUS -> VeylA11yVirtualTree.ACT_FOCUS
                AccessibilityNodeInfo.ACTION_SET_TEXT -> VeylA11yVirtualTree.ACT_SET_VALUE
                else -> 0
            }
            return controller.a11yTree.validateAction(virtualViewId, id.incarnation, requiredBit) ==
                A11yDispatchStatus.OK
        }
    }

    init {
        isFocusable = true
        isFocusableInTouchMode = true
        imeMirror.resyncFromEngine(imeMirror.key, retained.editorText, retained.selectionStart, retained.selectionEnd)
    }

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_MULTI_LINE
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_ACTION_DONE
        return object : BaseInputConnection(this, true) {
            override fun beginBatchEdit(): Boolean {
                imeMirror.beginBatchEdit()
                return true
            }

            override fun endBatchEdit(): Boolean = imeMirror.endBatchEdit()

            override fun setComposingText(text: CharSequence, newCursorPosition: Int): Boolean {
                val ok = imeMirror.setComposingText(imeMirror.key, text) == dev.agni.veyl.android.ImeResult.OK
                if (ok) syncEditorState()
                return ok
            }

            override fun commitText(text: CharSequence, newCursorPosition: Int): Boolean {
                val ok = imeMirror.commitText(imeMirror.key, text) == dev.agni.veyl.android.ImeResult.OK
                if (ok) syncEditorState()
                return ok
            }

            override fun finishComposingText(): Boolean {
                return imeMirror.finishComposingText(imeMirror.key) == dev.agni.veyl.android.ImeResult.OK
            }

            override fun setSelection(start: Int, end: Int): Boolean {
                val ok = imeMirror.setSelection(imeMirror.key, start, end) == dev.agni.veyl.android.ImeResult.OK
                if (ok) syncEditorState()
                return ok
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                val ok = imeMirror.deleteSurroundingText(imeMirror.key, beforeLength, afterLength) ==
                    dev.agni.veyl.android.ImeResult.OK
                if (ok) syncEditorState()
                return ok
            }

            override fun performEditorAction(editorAction: Int): Boolean {
                return imeMirror.performEditorAction(imeMirror.key, editorAction) ==
                    dev.agni.veyl.android.ImeResult.OK
            }

            private fun syncEditorState() {
                retained.editorText = imeMirror.text()
                retained.selectionStart = imeMirror.selStart
                retained.selectionEnd = imeMirror.selEnd
                controller.surface.requestFrame()
            }
        }
    }

    override fun getAccessibilityNodeProvider(): AccessibilityNodeProvider = a11yProvider

    override fun onTouchEvent(event: MotionEvent): Boolean {
        val density = resources.displayMetrics.density.coerceAtLeast(1f)
        val action = when (event.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> PointerAction.DOWN
            MotionEvent.ACTION_MOVE -> PointerAction.MOVE
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> PointerAction.UP
            MotionEvent.ACTION_CANCEL -> PointerAction.CANCEL
            else -> return super.onTouchEvent(event)
        }
        val ptrIdx = event.actionIndex
        val ptrId = event.getPointerId(ptrIdx)
        val tool = when (event.getToolType(ptrIdx)) {
            MotionEvent.TOOL_TYPE_STYLUS -> PointerTool.STYLUS
            MotionEvent.TOOL_TYPE_ERASER -> PointerTool.ERASER
            MotionEvent.TOOL_TYPE_MOUSE -> PointerTool.MOUSE
            else -> PointerTool.FINGER
        }
        // Forward historical samples before current sample for smooth high-rate touch/stylus input.
        if (action == PointerAction.MOVE) {
            for (h in 0 until event.historySize) {
                controller.surface.onPointer(
                    PointerAction.MOVE,
                    PointerSample(
                        pointerId = ptrId,
                        tool = tool,
                        xDp = event.getHistoricalX(ptrIdx, h) / density,
                        yDp = event.getHistoricalY(ptrIdx, h) / density,
                        pressure = event.getHistoricalPressure(ptrIdx, h),
                        tiltRad = event.getHistoricalAxisValue(MotionEvent.AXIS_TILT, ptrIdx, h),
                        eventTimeNanos = event.getHistoricalEventTime(h) * 1_000_000L,
                        historical = true,
                    ),
                )
            }
        }
        controller.surface.onPointer(
            action,
            PointerSample(
                pointerId = ptrId,
                tool = tool,
                xDp = event.getX(ptrIdx) / density,
                yDp = event.getY(ptrIdx) / density,
                pressure = event.getPressure(ptrIdx),
                tiltRad = event.getAxisValue(MotionEvent.AXIS_TILT, ptrIdx),
                eventTimeNanos = event.eventTime * 1_000_000L,
                historical = false,
            ),
        )
        return true
    }

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        val density = resources.displayMetrics.density.coerceAtLeast(1f)
        val action = when (event.actionMasked) {
            MotionEvent.ACTION_HOVER_ENTER -> PointerAction.HOVER_ENTER
            MotionEvent.ACTION_HOVER_MOVE -> PointerAction.HOVER_MOVE
            MotionEvent.ACTION_HOVER_EXIT -> PointerAction.HOVER_EXIT
            MotionEvent.ACTION_SCROLL -> PointerAction.SCROLL
            else -> return super.onGenericMotionEvent(event)
        }
        controller.surface.onPointer(
            action,
            PointerSample(
                pointerId = event.getPointerId(0),
                tool = PointerTool.MOUSE,
                xDp = if (action == PointerAction.SCROLL) event.getAxisValue(MotionEvent.AXIS_HSCROLL) else event.x / density,
                yDp = if (action == PointerAction.SCROLL) event.getAxisValue(MotionEvent.AXIS_VSCROLL) else event.y / density,
                pressure = 0f,
                tiltRad = 0f,
                eventTimeNanos = event.eventTime * 1_000_000L,
            ),
        )
        return true
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        controller.surface.onKey(
            KeySample(
                keyCode = keyCode,
                unicodeChar = event.unicodeChar,
                metaState = event.metaState,
                isDown = true,
                repeatCount = event.repeatCount,
                fromHardwareKeyboard = event.device?.isVirtual == false,
            )
        )
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        controller.surface.onKey(
            KeySample(
                keyCode = keyCode,
                unicodeChar = event.unicodeChar,
                metaState = event.metaState,
                isDown = false,
                repeatCount = event.repeatCount,
                fromHardwareKeyboard = event.device?.isVirtual == false,
            )
        )
        return true
    }

    override fun onFocusChanged(gainFocus: Boolean, direction: Int, previouslyFocusedRect: Rect?) {
        super.onFocusChanged(gainFocus, direction, previouslyFocusedRect)
        if (!gainFocus) {
            controller.surface.onFocusLost()
        }
    }
}

/**
 * Single-Activity offline Field Notes host using:
 * - Edge-to-edge custom `FieldNotesSurfaceView` with IME, TalkBack, multi-pointer, & single-owner insets
 * - Predictive back (`OnBackPressedCallback`) routed through `VeylSurfaceController`
 * - Retained ViewModel state + live `VeylSessionController` across config changes (no Activity leak)
 * - Bounded versioned `fn_state/1` Bundle save/restore across process death
 * - P1 SAF Open/CreateDocument via `SafValidation.readBoundedStream` & Share launcher
 */
class FieldNotesActivity : ComponentActivity(), SurfaceHolder.Callback2 {
    private lateinit var state: FieldNotesRetainedState
    private lateinit var controller: VeylSessionController
    private lateinit var surfaceView: FieldNotesSurfaceView

    private val safOpenLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        if (uri != null) {
            contentResolver.openInputStream(uri)?.let { stream ->
                val res = SafValidation.readBoundedStream(
                    uri = uri.toString(),
                    stream = stream,
                    streamKind = SafStreamKind.REGULAR,
                    maxBytes = 32_768,
                    validateUtf8 = true,
                )
                if (res is ServiceResult.Success) {
                    val decoded = String(res.value.bytes, Charsets.UTF_8)
                    state.editorText = decoded
                    state.selectionStart = decoded.length
                    state.selectionEnd = decoded.length
                    surfaceView.imeMirror.resyncFromEngine(
                        surfaceView.imeMirror.key,
                        decoded,
                        state.selectionStart,
                        state.selectionEnd,
                    )
                }
            }
        }
    }

    private val safCreateLauncher = registerForActivityResult(
        ActivityResultContracts.CreateDocument("text/plain")
    ) { uri: Uri? ->
        if (uri != null) {
            contentResolver.openOutputStream(uri)?.use { stream ->
                stream.write(state.editorText.toByteArray(Charsets.UTF_8))
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val dm = resources.displayMetrics
        val density = dm.density.coerceAtLeast(1f)
        val fontScale = resources.configuration.fontScale.coerceAtLeast(0.5f)

        state = ViewModelProvider(this)[FieldNotesRetainedState::class.java]
        controller = state.ensureController(density, fontScale)
        state.restoreFrom(savedInstanceState)

        surfaceView = FieldNotesSurfaceView(this, controller, state).apply {
            holder.addCallback(this@FieldNotesActivity)
            setOnApplyWindowInsetsListener { _: View, insets: WindowInsets ->
                val statusTop = insets.systemWindowInsetTop / density
                val navBottom = insets.systemWindowInsetBottom / density
                controller.surface.onInsetsChanged(
                    WindowInsetsSnapshot(
                        statusBars = InsetsDp(top = statusTop),
                        navigationBars = InsetsDp(bottom = navBottom),
                        owner = InsetOwner.VEYL_CONTENT,
                    )
                )
                // Single-owner inset policy: forward insets to Veyl content without padding View.
                insets
            }
        }
        setContentView(surfaceView)

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (controller.surface.onPredictiveBackInvoked()) {
                    return
                }
                isEnabled = false
                onBackPressedDispatcher.onBackPressed()
            }
        })
    }

    override fun onStart() {
        super.onStart()
        controller.onStart()
    }

    override fun onResume() {
        super.onResume()
        controller.onResume()
    }

    override fun onPause() {
        controller.onPause()
        super.onPause()
    }

    override fun onStop() {
        controller.onStop()
        super.onStop()
    }

    fun launchSafImport() {
        safOpenLauncher.launch(arrayOf("text/plain", "text/markdown"))
    }

    fun launchSafExport(suggestedName: String = "field-note.txt") {
        safCreateLauncher.launch(suggestedName)
    }

    fun launchShareNote() {
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_TEXT, state.editorText)
        }
        startActivity(Intent.createChooser(send, "Share note"))
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putAll(state.toBundle())
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        controller.onTrimMemory(level)
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        val surface = holder.surface ?: return
        if (!surface.isValid) return
        state.nativeBridge?.attachSurfaceObject(surface)
        val f = holder.surfaceFrame
        controller.surface.onSurfaceCreated(
            System.identityHashCode(surface).toLong().and(0xFFFF_FFFFL),
            f.width(),
            f.height(),
        )
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        controller.surface.onSurfaceChanged(width, height)
    }

    override fun surfaceRedrawNeeded(holder: SurfaceHolder) {
        controller.surface.requestFrame()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        controller.surface.onSurfaceDestroyed()
    }

    fun isClosed(): Boolean = controller.lifecycle == LifecyclePhase.CLOSED
}
