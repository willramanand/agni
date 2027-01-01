package com.agni.services.core

/**
 * Stable numeric error taxonomy matching schema/wire-v1.json and android-services/src/lib.agni.
 * NEVER parse localized exception strings to classify errors.
 */
enum class ServiceError(val code: Int, val wireName: String) {
    OK(0, "ok"),
    UNAVAILABLE(1, "unavailable"),
    UNSUPPORTED_API(2, "unsupported_api"),
    PERMISSION_DENIED(3, "permission_denied"),
    SETTINGS_REQUIRED(4, "settings_required"),
    USER_CANCELLED(5, "user_cancelled"),
    LIFECYCLE_CANCELLED(6, "lifecycle_cancelled"),
    INVALID_ARGUMENT(7, "invalid_argument"),
    RESOURCE_EXHAUSTED(8, "resource_exhausted"),
    PROVIDER_FAILURE(9, "provider_failure");

    companion object {
        fun fromCode(code: Int): ServiceError =
            entries.firstOrNull { it.code == code } ?: PROVIDER_FAILURE
    }
}

enum class CapabilityState(val code: Int) {
    AVAILABLE(0),
    UNAVAILABLE(1),
    UNSUPPORTED_API(2),
    PERMISSION_REQUIRED(3),
    SETTINGS_REQUIRED(4),
    MISSING_HARDWARE(5),
    TEST_ONLY(6);

    companion object {
        fun fromCode(code: Int): CapabilityState =
            entries.firstOrNull { it.code == code } ?: UNAVAILABLE
    }
}

enum class TerminalState(val code: Int) {
    PENDING(0),
    COMPLETED(1),
    CANCELLED(2),
    FAILED(3),
}

enum class CancelReason(val code: Int) {
    NONE(0),
    USER(1),
    LIFECYCLE(2),
    SESSION_CLOSED(3),
    TIMEOUT(4),
}

enum class ServiceId(val code: Int) {
    CORE(0),
    P0_LIFECYCLE(1),
    P0_IME(2),
    P0_STORAGE(3),
    P0_CLIPBOARD(4),
    P0_PERMISSIONS(5),
    P1_SAF(6),
    P1_SHARE(7),
    P1_INTENTS(8),
    P1_NOTIFICATIONS(9),
    P1_CONNECTIVITY(10),
    P2_CAMERA_PICKER(11),
    P2_LOCATION(12),
    P2_BIOMETRICS(13),
    P2_SENSORS(14),
    P3_WORKMANAGER(15),
    P3_APPWIDGET(16),
    P4_BILLING(17),
    P4_MEDIA(18);

    companion object {
        fun fromCode(code: Int): ServiceId? = entries.firstOrNull { it.code == code }
    }
}

enum class WireOp(val code: Int) {
    CAPABILITIES_SNAPSHOT(1),
    REQUEST_SUBMIT(2),
    REQUEST_CANCEL(3),
    REQUEST_COMPLETE(4),
    OBSERVER_SUBSCRIBE(5),
    OBSERVER_EVENT(6),
    OBSERVER_UNSUBSCRIBE(7),
    SESSION_CLOSE(8),
    RECONCILE_PENDING(9);

    companion object {
        fun fromCode(code: Int): WireOp? = entries.firstOrNull { it.code == code }
    }
}
