import com.agni.services.core.*
import com.agni.services.p0.*
import com.agni.services.p1.*
import com.agni.services.p2.biometrics.*
import com.agni.services.p2.camera.*
import com.agni.services.p2.location.*
import com.agni.services.p2.sensors.*
import com.agni.services.p3.widget.*
import com.agni.services.p3.work.*
import com.agni.services.p4.billing.*
import com.agni.services.p4.media.*
import java.io.Closeable
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

private var passed = 0
private var failed = 0

private fun check(name: String, cond: Boolean, detail: String = "") {
    if (cond) {
        passed++
    } else {
        failed++
        System.err.println("FAIL: $name${if (detail.isNotEmpty()) " ($detail)" else ""}")
    }
}

private fun testA801CoreAndWire() {
    // Error taxonomy completeness (never localized).
    check("a8_01_error_count", ServiceError.entries.size == 10)
    check("a8_01_unknown_err_maps_provider", ServiceError.fromCode(999) == ServiceError.PROVIDER_FAILURE)

    // Wire v1 round-trip and negative controls.
    val payload = "hello-agni-\uD83D\uDE00".toByteArray(Charsets.UTF_8)
    val hdr = WireFrameHeader(
        op = WireOp.REQUEST_SUBMIT,
        serviceId = ServiceId.P1_SAF,
        error = ServiceError.OK,
        flags = 0x1234,
        sessionGeneration = 7,
        requestId = 42L,
        payloadLen = payload.size,
    )
    val enc = WireCodecV1.encode(hdr, payload)
    check("a8_01_wire_encode_ok", enc.isOk)
    val raw = enc.getOrNull()!!
    check("a8_01_wire_header_size", raw.size == WireCodecV1.HEADER_BYTES + payload.size)
    val dec = WireCodecV1.decode(raw)
    check("a8_01_wire_decode_ok", dec.isOk && dec.getOrNull() == WireFrame(hdr, payload))

    val badMagic = raw.copyOf().apply { this[0] = 'X'.code.toByte() }
    check("a8_01_wire_bad_magic", WireCodecV1.decode(badMagic).error == ServiceError.INVALID_ARGUMENT)
    val badVer = raw.copyOf().apply { this[4] = 99 }
    check("a8_01_wire_bad_version", WireCodecV1.decode(badVer).error == ServiceError.UNSUPPORTED_API)
    check("a8_01_wire_truncated", WireCodecV1.decode(raw.copyOf(10)).error == ServiceError.INVALID_ARGUMENT)

    // Session ownership, launcher guard, dialog guard, single terminal outcome, late handles.
    val session = HostCoordinator(sessionGeneration = 3, apiLevel = 35, maxInflight = 4)
    check("a8_01_launcher_before_started", session.registerLauncher("saf_open").isOk)
    session.markStarted()
    check("a8_01_launcher_after_started_rejected", session.registerLauncher("late").error == ServiceError.INVALID_ARGUMENT)

    val handleClosed = AtomicBoolean(false)
    val sub1 = session.submit(ServiceId.P1_SAF, usesDialog = true, initialHandle = Closeable { handleClosed.set(true) })
    check("a8_01_submit_dialog_ok", sub1.isOk)
    val (req1, tok1) = sub1.getOrNull()!!
    check("a8_01_dialog_conflict_rejected", session.submit(ServiceId.P0_PERMISSIONS, usesDialog = true).error == ServiceError.RESOURCE_EXHAUSTED)

    // Cancel fires listener, releases handle and dialog guard.
    val cancelSeen = AtomicBoolean(false)
    tok1.onCancel { cancelSeen.set(it == CancelReason.USER) }
    check("a8_01_cancel_wins", session.cancel(req1.requestId, CancelReason.USER))
    check("a8_01_cancel_listener_fired", cancelSeen.get())
    check("a8_01_initial_handle_closed", handleClosed.get())
    check("a8_01_dialog_guard_released", session.activeDialogRequest == 0L)

    // Late completion loses AND releases late handle immediately.
    val lateHandleClosed = AtomicBoolean(false)
    check("a8_01_late_complete_loses", !session.complete(req1.requestId, ServiceError.OK, Closeable { lateHandleClosed.set(true) }))
    check("a8_01_late_handle_released", lateHandleClosed.get())
    check("a8_01_state_stays_cancelled", session.stateOf(req1.requestId) == TerminalState.CANCELLED)

    // Concurrent single terminal outcome stress.
    val raceReq = session.submit(ServiceId.P0_STORAGE).getOrNull()!!.first
    val winners = AtomicInteger(0)
    val startLatch = CountDownLatch(1)
    val doneLatch = CountDownLatch(8)
    repeat(8) { idx ->
        Thread {
            startLatch.await()
            val won = if (idx % 2 == 0) {
                session.complete(raceReq.requestId, ServiceError.OK)
            } else {
                session.cancel(raceReq.requestId, CancelReason.LIFECYCLE)
            }
            if (won) winners.incrementAndGet()
            doneLatch.countDown()
        }.start()
    }
    startLatch.countDown()
    doneLatch.await()
    check("a8_01_single_terminal_race", winners.get() == 1)

    // Reconciliation policy: NEVER auto-reissue prompts, purchases, or shares.
    session.recordPersistedOp(PersistedOp(10, ServiceId.P0_PERMISSIONS, PersistedOpKind.PERMISSION_PROMPT, TerminalState.PENDING))
    session.recordPersistedOp(PersistedOp(11, ServiceId.P4_BILLING, PersistedOpKind.PURCHASE, TerminalState.PENDING))
    session.recordPersistedOp(PersistedOp(12, ServiceId.P1_SHARE, PersistedOpKind.SHARE, TerminalState.PENDING))
    session.recordPersistedOp(PersistedOp(13, ServiceId.P3_WORKMANAGER, PersistedOpKind.WORK_JOB, TerminalState.PENDING))
    val recs = session.reconcilePersistedOps()
    check("a8_01_reconcile_count", recs.size == 4)
    check("a8_01_no_auto_reissue_any", recs.none { it.autoReissued })
    check("a8_01_prompt_interrupted", recs[0].decision == ReconcileDecision.MARK_INTERRUPTED_NO_REISSUE)
    check("a8_01_purchase_interrupted", recs[1].decision == ReconcileDecision.MARK_INTERRUPTED_NO_REISSUE)
    check("a8_01_share_interrupted", recs[2].decision == ReconcileDecision.MARK_INTERRUPTED_NO_REISSUE)
    check("a8_01_work_resumable", recs[3].decision == ReconcileDecision.RESUME_IDEMPOTENT_JOB)

    // Observers + idempotent close leaves zero leaks.
    var unsubCount = 0
    val obs = session.trackObserver { unsubCount++ }.getOrNull()!!
    val pendingBeforeClose = session.submit(ServiceId.P1_CONNECTIVITY, initialHandle = Closeable {}).getOrNull()!!.first
    session.close()
    session.close() // Idempotent.
    obs.close()
    check("a8_01_close_cancels_pending", session.stateOf(pendingBeforeClose.requestId) == TerminalState.CANCELLED)
    check("a8_01_obs_unsub_once", unsubCount == 1)
    check("a8_01_session_clean", session.isClean())
    check("a8_01_submit_after_close", session.submit(ServiceId.P0_STORAGE).error == ServiceError.LIFECYCLE_CANCELLED)
}

private fun testA802P0Core() {
    // Lifecycle, safe-area insets, main-thread scheduler.
    val lc = FakeP0LifecycleBackend(1)
    check("a8_02_lc_fg_false_created", !lc.isForeground)
    check("a8_02_lc_resume", lc.transition(LifecyclePhase.RESUMED).isOk && lc.isForeground)
    check("a8_02_insets_valid", lc.updateInsets(SafeAreaInsets(24, 16, 0, 0, 300, 12, 1)).isOk)
    check("a8_02_insets_stale_gen", lc.updateInsets(SafeAreaInsets(0, 0, 0, 0, 0, 0, 0)).error == ServiceError.INVALID_ARGUMENT)
    check("a8_02_insets_negative", lc.updateInsets(SafeAreaInsets(-1, 0, 0, 0, 0, 0, 2)).error == ServiceError.INVALID_ARGUMENT)
    var ran = 0
    lc.postMain(100) { ran++ }
    lc.postMain(500) { ran++ }
    check("a8_02_drain_off_main_rejected", lc.drainDue(200, onMainThread = false).error == ServiceError.INVALID_ARGUMENT)
    check("a8_02_drain_due_ok", lc.drainDue(200, onMainThread = true).isOk && ran == 1)
    lc.transition(LifecyclePhase.DESTROYED)
    check("a8_02_destroy_drops_queued", lc.droppedOnDestroy == 1)
    check("a8_02_post_after_destroy", lc.postMain(600) {}.error == ServiceError.LIFECYCLE_CANCELLED)

    // IME bridge aligned with Veyl A7-07.
    val ime = FakeP0ImeBackend()
    val k0 = ImeEditorKey(sessionGeneration = 1, editorId = 7L, editorGeneration = 1, documentRevision = 0L)
    ime.bindEditor(k0, sensitive = true, action = ImeAction.DONE)
    check("a8_02_ime_sensitive_redacted", ime.redactedPreview(k0, "hunter2") == "[REDACTED]")
    val edit1 = ime.applyEdit(ImeEditUpdate(k0, 5, 5, 5, 0, 5))
    check("a8_02_ime_edit_advances_rev", edit1.isOk && edit1.getOrNull()!!.documentRevision == 1L)
    check("a8_02_ime_stale_rev_rejected", ime.applyCommand(k0, ImeCommand.HIDE).error == ServiceError.INVALID_ARGUMENT)
    check("a8_02_ime_current_rev_ok", ime.applyCommand(edit1.getOrNull()!!, ImeCommand.FINISH_COMPOSING).isOk)

    // App-private storage: traversal guard, atomic versioned write, backup recovery, quota, corrupt.
    val st = FakeP0StorageBackend(quotaBytes = 32)
    check("a8_02_path_traversal_rejected", st.writeAtomic(StorageRoot.FILES, "../evil", byteArrayOf(1)).error == ServiceError.INVALID_ARGUMENT)
    check("a8_02_path_abs_rejected", st.writeAtomic(StorageRoot.FILES, "/etc/passwd", byteArrayOf(1)).error == ServiceError.INVALID_ARGUMENT)
    check("a8_02_write_v1", st.writeAtomic(StorageRoot.FILES, "notes/a.txt", "v1data".toByteArray()).isOk)
    check("a8_02_write_v2", st.writeAtomic(StorageRoot.FILES, "notes/a.txt", "v2data!".toByteArray()).isOk)
    st.corruptCurrentForTest(StorageRoot.FILES, "notes/a.txt")
    val rec = st.read(StorageRoot.FILES, "notes/a.txt")
    check("a8_02_recover_backup", rec.isOk && rec.getOrNull()!!.recoveredFromBackup && rec.getOrNull()!!.version == 1L)
    check("a8_02_quota_enforced", st.writeAtomic(StorageRoot.CACHE, "big.bin", ByteArray(40)).error == ServiceError.RESOURCE_EXHAUSTED)

    // Clipboard: foreground-only, plain-text conversion, sensitive refusal.
    val cb = FakeP0ClipboardBackend()
    check("a8_02_clip_bg_write_denied", cb.writePlainText("hi", isForeground = false, fromSensitiveField = false).error == ServiceError.PERMISSION_DENIED)
    check("a8_02_clip_sensitive_refused", cb.writePlainText("pw", isForeground = true, fromSensitiveField = true).error == ServiceError.INVALID_ARGUMENT)
    check("a8_02_clip_plain_text", cb.writePlainText("a\u0000b\u0007\nc", isForeground = true, fromSensitiveField = false).isOk)
    check("a8_02_clip_control_stripped", cb.readPlainText(isForeground = true).getOrNull()!!.text == "ab\nc")
    cb.sensitive = true
    check("a8_02_clip_sensitive_read_denied", cb.readPlainText(isForeground = true, allowSensitive = false).error == ServiceError.PERMISSION_DENIED)

    // Permissions coordinator.
    val perm = FakeP0PermissionsBackend()
    check("a8_02_perm_begin", perm.beginRequest("android.permission.CAMERA", 1L).isOk)
    check("a8_02_perm_dialog_guard", perm.beginRequest("android.permission.RECORD_AUDIO", 2L).error == ServiceError.RESOURCE_EXHAUSTED)
    perm.onRecreated() // Must NOT auto-reissue.
    check("a8_02_perm_recreate_clears", perm.beginRequest("android.permission.CAMERA", 3L).isOk)
    check("a8_02_perm_grant", perm.resolveRequest(3L, "android.permission.CAMERA", PermissionState.GRANTED, false).isOk)
    perm.onRevoked("android.permission.CAMERA")
    check("a8_02_perm_revoked", perm.status("android.permission.CAMERA") == PermissionState.REVOKED)
    perm.beginRequest("android.permission.CAMERA", 4L)
    perm.resolveRequest(4L, "android.permission.CAMERA", PermissionState.DENIED_PERMANENTLY, true)
    check("a8_02_perm_settings_required", perm.beginRequest("android.permission.CAMERA", 5L).error == ServiceError.SETTINGS_REQUIRED)
}

private fun testA803P1SafAndShare() {
    val saf = FakeP1SafBackend()
    // Reject physical paths / file:// URIs.
    check("a8_03_reject_file_uri", saf.readDocument("file:///sdcard/note.txt").error == ServiceError.INVALID_ARGUMENT)
    check("a8_03_reject_phys_path", saf.readDocument("/data/user/0/note.txt").error == ServiceError.INVALID_ARGUMENT)

    // Unknown-length/virtual/cloud/non-seekable split UTF-8 multibyte (emoji + CJK + combining).
    val unicodeDoc = "café 日本語 \uD83D\uDE80\uD83D\uDC68\u200D\uD83D\uDCBB".toByteArray(Charsets.UTF_8)
    for ((kind, chunk) in listOf(
        SafStreamKind.UNKNOWN_LENGTH to 1,
        SafStreamKind.VIRTUAL to 2,
        SafStreamKind.CLOUD to 3,
        SafStreamKind.NON_SEEKABLE to 5,
    )) {
        val uri = "content://com.example.doc/${kind.name}"
        saf.seedDocument(uri, unicodeDoc, kind, chunkSize = chunk)
        val r = saf.readDocument(uri, maxBytes = 1024, validateUtf8 = true)
        check("a8_03_utf8_${kind.name}_c$chunk", r.isOk && r.getOrNull()!!.bytes.contentEquals(unicodeDoc))
    }

    // Size limit enforced on unknown-length/virtual stream.
    saf.seedDocument("content://com.example.doc/huge", ByteArray(200) { 'A'.code.toByte() }, SafStreamKind.UNKNOWN_LENGTH, chunkSize = 13)
    check("a8_03_size_limit_enforced", saf.readDocument("content://com.example.doc/huge", maxBytes = 64).error == ServiceError.RESOURCE_EXHAUSTED)

    // Invalid UTF-8: overlong, surrogate, truncated trailing sequence.
    saf.seedDocument("content://com.example.doc/overlong", byteArrayOf(0xC0.toByte(), 0xAF.toByte()), SafStreamKind.REGULAR, chunkSize = 1)
    check("a8_03_reject_overlong_utf8", saf.readDocument("content://com.example.doc/overlong").error == ServiceError.INVALID_ARGUMENT)
    saf.seedDocument("content://com.example.doc/surrogate", byteArrayOf(0xED.toByte(), 0xA0.toByte(), 0x80.toByte()), SafStreamKind.REGULAR, chunkSize = 1)
    check("a8_03_reject_surrogate_utf8", saf.readDocument("content://com.example.doc/surrogate").error == ServiceError.INVALID_ARGUMENT)
    saf.seedDocument("content://com.example.doc/trunc", byteArrayOf(0xF0.toByte(), 0x9F.toByte()), SafStreamKind.REGULAR, chunkSize = 1)
    check("a8_03_reject_truncated_utf8", saf.readDocument("content://com.example.doc/trunc").error == ServiceError.INVALID_ARGUMENT)

    // Mid-read cancellation closes stream immediately.
    val preCancelled = object : CancellationToken {
        override val isCancelled = true
        override val reason = CancelReason.USER
        override fun onCancel(listener: (CancelReason) -> Unit) = Closeable {}
    }
    check(
        "a8_03_mid_read_cancel",
        saf.readDocument("content://com.example.doc/huge", maxBytes = 1024, cancellation = preCancelled).error == ServiceError.USER_CANCELLED,
    )
    check("a8_03_zero_leaked_streams", saf.leakedStreamCount == 0, "leaked=${saf.leakedStreamCount}")

    // Transactional write rollback preserves prior state.
    val txUri = "content://com.example.doc/tx"
    saf.writeDocumentTransactional(txUri, "orig".toByteArray())
    saf.failWriteOnCommit = true
    check("a8_03_tx_fail_rollback", saf.writeDocumentTransactional(txUri, "broken".toByteArray()).error == ServiceError.PROVIDER_FAILURE)
    check("a8_03_tx_prior_preserved", saf.storedBytes(txUri)!!.contentEquals("orig".toByteArray()))

    // Explicit persistable grants + share validation.
    check("a8_03_grant_take", saf.takePersistableGrant(txUri, PersistableGrantMode.READ_WRITE).isOk)
    check("a8_03_grant_count", saf.activePersistableGrantCount() == 1)
    check("a8_03_grant_release", saf.releasePersistableGrant(txUri) && saf.activePersistableGrantCount() == 0)
    check("a8_03_share_reject_file_uri", saf.share(ShareRequest("text/plain", contentUri = "file:///x")).error == ServiceError.INVALID_ARGUMENT)
    check("a8_03_share_content_uri_ok", saf.share(ShareRequest("text/plain", contentUri = txUri, subject = "Note")).isOk)
}

private fun testA804P1IntentsNotifsConn() {
    val router = FakeP1IntentBackend(allowedHosts = setOf("notes.agni.dev"), hasHandler = true)
    check("a8_04_intent_cold", router.dispatch(AppLinkEvent(IntentDelivery.COLD, "https", "notes.agni.dev", "/n/1", 101L)).isOk)
    check("a8_04_intent_repeat_deduped", router.dispatch(AppLinkEvent(IntentDelivery.REPEAT, "https", "notes.agni.dev", "/n/1", 101L)).isOk && router.deliveredEvents.size == 1)
    check("a8_04_intent_bad_scheme", router.dispatch(AppLinkEvent(IntentDelivery.WARM, "javascript", "notes.agni.dev", "/")).error == ServiceError.INVALID_ARGUMENT)
    check("a8_04_intent_bad_host", router.dispatch(AppLinkEvent(IntentDelivery.WARM, "https", "evil.example", "/")).error == ServiceError.INVALID_ARGUMENT)
    val noHandler = FakeP1IntentBackend(allowedHosts = setOf("notes.agni.dev"), hasHandler = false)
    check("a8_04_intent_no_handler", noHandler.dispatch(AppLinkEvent(IntentDelivery.COLD, "https", "notes.agni.dev", "/")).error == ServiceError.UNAVAILABLE)

    val n33 = FakeP1NotificationBackend(apiLevel = 33, permissionGranted = false)
    n33.registerChannel(NotificationChannelSpec("general", "General", enabled = true, importance = 3))
    n33.registerChannel(NotificationChannelSpec("muted", "Muted", enabled = false, importance = 0))
    check("a8_04_notif_api33_perm_denied", n33.post("general", "Hi", "Body").error == ServiceError.PERMISSION_DENIED)
    n33.permissionGranted = true
    check("a8_04_notif_disabled_channel", n33.post("muted", "Hi", "Body").error == ServiceError.SETTINGS_REQUIRED)
    check("a8_04_notif_ok", n33.post("general", "Hi", "Body").isOk && n33.postedCount == 1)
    val n28 = FakeP1NotificationBackend(apiLevel = 28, permissionGranted = false)
    n28.registerChannel(NotificationChannelSpec("general", "General", enabled = true, importance = 3))
    check("a8_04_notif_api28_no_runtime_perm", n28.post("general", "Hi", "Body").isOk)

    val conn = FakeP1ConnectivityBackend()
    var events = 0
    val sub = conn.subscribe { events++ }
    check("a8_04_conn_unattached_reject", conn.emitForTest(ConnectivitySnapshot(true, true, false, NetworkTransport.WIFI, 1)).error == ServiceError.LIFECYCLE_CANCELLED)
    conn.attach()
    check("a8_04_conn_online", conn.emitForTest(ConnectivitySnapshot(true, true, false, NetworkTransport.WIFI, 1)).isOk && conn.effectiveOnline && events == 1)
    conn.setOfflineOverride(true)
    check("a8_04_conn_offline_override", !conn.effectiveOnline)
    sub.close()
    conn.detach()
    check("a8_04_conn_detached", conn.emitForTest(ConnectivitySnapshot(false, false, false, NetworkTransport.NONE, 2)).error == ServiceError.LIFECYCLE_CANCELLED)
}

private fun testA805A806P2() {
    val cam = FakeCameraPickerBackend(hasCameraHardware = false, permissionGranted = false)
    check("a8_05_picker_no_cam_perm_ok", cam.validatePickerResult(MediaPickerFilter.IMAGE, false, "content://media/1", "image/png").isOk)
    check("a8_05_cam_no_hw", cam.startPreview(1L).error == ServiceError.UNAVAILABLE)
    cam.hasCameraHardware = true
    check("a8_05_cam_no_perm", cam.startPreview(1L).error == ServiceError.PERMISSION_DENIED)
    cam.permissionGranted = true
    check("a8_05_cam_preview_ok", cam.startPreview(1L).isOk)
    val f = cam.captureFrame().getOrNull()!!
    cam.onPermissionRevoked()
    check("a8_05_cam_revoke_releases_all", cam.liveSurfaceCount == 0 && cam.liveFrameHandleCount == 0)
    f.close()

    val loc = FakeLocationBackend(grantedPrecision = LocationPrecision.APPROXIMATE)
    check("a8_06_loc_degrade_coarse", loc.effectivePrecision(LocationPrecision.PRECISE) == LocationPrecision.APPROXIMATE)
    check("a8_06_loc_start", loc.startForegroundUpdates(LocationPrecision.PRECISE) {}.isOk && loc.active)
    loc.onBackground()
    check("a8_06_loc_bg_stop", !loc.active)
    check("a8_06_loc_bg_refused", loc.startForegroundUpdates(LocationPrecision.APPROXIMATE) {}.error == ServiceError.PERMISSION_DENIED)

    val bio = FakeBiometricsBackend(BiometricHardwareStatus.MISSING_HARDWARE)
    check("a8_06_bio_missing_hw", bio.beginPrompt(true, "Unlock") {}.error == ServiceError.UNAVAILABLE)
    bio.hardwareStatus = BiometricHardwareStatus.NOT_ENROLLED
    check("a8_06_bio_not_enrolled", bio.beginPrompt(true, "Unlock") {}.error == ServiceError.SETTINGS_REQUIRED)
    bio.hardwareStatus = BiometricHardwareStatus.READY
    var bioErr: ServiceError? = null
    check("a8_06_bio_start", bio.beginPrompt(true, "Unlock") { bioErr = it.error }.isOk)
    bio.cancelPrompt()
    check("a8_06_bio_cancel", bioErr == ServiceError.USER_CANCELLED && !bio.promptActive)

    val sensors = FakeSensorsBackend()
    var sampleCount = 0
    check("a8_06_sensor_sub", sensors.subscribe(1, 1000) { sampleCount++ }.isOk) // Clamped to 20ms
    check("a8_06_sensor_first", sensors.emitForTest(SensorSample(1, 100_000_000L, floatArrayOf(0f))))
    check("a8_06_sensor_rate_drop", !sensors.emitForTest(SensorSample(1, 105_000_000L, floatArrayOf(0f))))
    check("a8_06_sensor_next_ok", sensors.emitForTest(SensorSample(1, 125_000_000L, floatArrayOf(0f))))
    sensors.onBackground()
    check("a8_06_sensor_bg_unsub", sensors.activeCount == 0 && sensors.unsubscribedOnBgCount == 1)
}

private fun testA807P3() {
    val wm = FakeWorkManagerBackend()
    val bad = WorkDescriptor(schemaVersion = 9, idempotencyKey = "k1", workerTag = "sync")
    check("a8_07_wm_bad_schema", wm.enqueueUnique(bad).error == ServiceError.INVALID_ARGUMENT)
    val job = WorkDescriptor(1, "sync-1", "sync", NetworkConstraint.UNMETERED, maxRetries = 2)
    check("a8_07_wm_enqueue", wm.enqueueUnique(job).isOk)
    check("a8_07_wm_dup_idempotent", wm.enqueueUnique(job).isOk)
    check("a8_07_wm_metered_blocked", wm.runAttemptForTest("sync-1", connected = true, metered = true, succeed = true).error == ServiceError.UNAVAILABLE)
    check("a8_07_wm_retry_1", wm.runAttemptForTest("sync-1", connected = true, metered = false, succeed = false).error == ServiceError.UNAVAILABLE)
    check("a8_07_wm_succeed", wm.runAttemptForTest("sync-1", connected = true, metered = false, succeed = true).isOk)
    check("a8_07_wm_state_succeeded", wm.stateOf("sync-1") == WorkJobState.SUCCEEDED)
    check("a8_07_wm_cancel_after_done_false", !wm.cancel("sync-1"))

    val w = FakeAppWidgetBackend()
    val snap = WidgetSnapshot(1, 10, 180, 110, 1000L, 5000L, "Notes", "3 pinned")
    check("a8_07_widget_put", w.putSnapshot(snap).isOk)
    check("a8_07_widget_not_stale", !w.getSnapshot(10)!!.isStale(4000L))
    check("a8_07_widget_stale", w.getSnapshot(10)!!.isStale(7000L))
    check("a8_07_widget_resize", w.resize(10, 250, 120).isOk && w.getSnapshot(10)!!.widthDp == 250)
    check("a8_07_widget_remove", w.remove(10) && w.getSnapshot(10) == null)
}

private fun testA808P4() {
    var verifyResult = false
    val billing = FakeBillingBackend(testModeOnly = true) { _, _ -> verifyResult }
    check("a8_08_billing_test_guard", billing.canLaunchPurchase(isProductionSku = true).error == ServiceError.PERMISSION_DENIED)
    check("a8_08_billing_sandbox_ok", billing.canLaunchPurchase(isProductionSku = false).isOk)
    billing.reconcilePurchase("tok-1", "pro_test", PurchaseState.PENDING)
    check("a8_08_billing_pending_not_entitled", !billing.isEntitled("pro_test"))
    billing.reconcilePurchase("tok-1", "pro_test", PurchaseState.PURCHASED)
    check("a8_08_billing_unverified_not_entitled", !billing.isEntitled("pro_test"))
    verifyResult = true
    billing.reconcilePurchase("tok-2", "pro_test", PurchaseState.PURCHASED)
    check("a8_08_billing_verified_entitled", billing.isEntitled("pro_test"))
    billing.reconcilePurchase("tok-2", "pro_test", PurchaseState.PURCHASED)
    check("a8_08_billing_replay_counted", billing.replayedCount == 1L)

    val media = FakeMediaBackend(focusAvailable = false)
    check("a8_08_media_focus_denied", media.play().error == ServiceError.UNAVAILABLE)
    media.focusAvailable = true
    check("a8_08_media_play", media.play().isOk && media.playbackState == PlaybackState.PLAYING)
    media.onAudioFocusChange(AudioFocusChange.LOSS_TRANSIENT_CAN_DUCK)
    check("a8_08_media_duck", media.playbackState == PlaybackState.DUCKED && media.volumePercent == 25)
    media.onAudioFocusChange(AudioFocusChange.GAIN)
    check("a8_08_media_unduck", media.playbackState == PlaybackState.PLAYING && media.volumePercent == 100)
    media.onAudioFocusChange(AudioFocusChange.LOSS_TRANSIENT)
    check("a8_08_media_transient_pause", media.playbackState == PlaybackState.PAUSED)
    media.onAudioFocusChange(AudioFocusChange.GAIN)
    check("a8_08_media_resume", media.playbackState == PlaybackState.PLAYING)
    media.onRouteChanged(AudioRoute.SPEAKER, becameNoisy = true)
    check("a8_08_media_noisy_pause", media.playbackState == PlaybackState.PAUSED)
    media.close()
    check("a8_08_media_closed", media.playbackState == PlaybackState.STOPPED && media.play().error == ServiceError.LIFECYCLE_CANCELLED)
}

fun main() {
    testA801CoreAndWire()
    testA802P0Core()
    testA803P1SafAndShare()
    testA804P1IntentsNotifsConn()
    testA805A806P2()
    testA807P3()
    testA808P4()
    println("A8_CONTRACT_SUITE passed=$passed failed=$failed")
    if (failed > 0) kotlin.system.exitProcess(1)
}
