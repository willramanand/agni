# Independent Pure C/Kotlin Reference Control (`QA-01`)

Zero Agni code. Establishes the version-locked NDK r30 (`30.0.16248370`) + Kotlin JNI control baseline:

- `ref_total(quantity, unit_price_cents, out_total)` — checked `int64_t` multiplication (rejects negative and overflow).
- `ref_transform(in_bytes, in_len, out_bytes, out_cap, out_len)` — strict UTF-8 validation, rejects surrogates/invalid sequences, caller-owned buffer capacity check, `memmove` overlap safety, preserves embedded NUL and non-ASCII bytes.
- `RefNative` (`internal object`) — instance native methods (`(JNIEnv*, jobject, ...)`) registered via `JNI_OnLoad` / `RegisterNatives`.
- Built with `-fvisibility=hidden`, `-ffixed-x18` (on `arm64-v8a`), `-Wl,-z,max-page-size=16384`, `-Wl,--build-id=sha1`, `-Wl,-z,defs`.
