# Android Platform Services Support Matrix (A8-10)

| Service | Batch | Agni | JVM Fake | ART Emu (Contract) | SDK Compile | Physical | Permissions | Blocked / Notes |
|---|---|---|---|---|---|---|---|---|
| `core` | A8-01 | OK | OK | OK (137/137) | OK | Blocked | none | physical ARM64 on-device verification |
| `p0-lifecycle-insets-scheduler` | P0 (A8-02) | OK | OK | OK (137/137) | OK | Blocked | none | live Activity rotation/cutout/IME inset frame trace on device |
| `p0-ime` | P0 (A8-02) | OK | OK | OK (137/137) | OK | Blocked | none | live Gboard/CJK/BiDi IME composition test on device |
| `p0-storage` | P0 (A8-02) | OK | OK | OK (137/137) | OK | Blocked | none | real power-loss fsync test on device flash |
| `p0-clipboard` | P0 (A8-02) | OK | OK | OK (137/137) | OK | Blocked | none | Android 13+ system clipboard sensitive toast check on device |
| `p0-permissions` | P0 (A8-02) | OK | OK | OK (137/137) | OK | Blocked | none | live system permission dialog flow & revoke-in-Settings round-trip |
| `p1-saf-share` | P1 (A8-03) | OK | OK | OK (137/137) | OK | Blocked | none | live cloud/virtual DocumentsProvider test (e.g. Drive) on device |
| `p1-intents-applinks` | P1 (A8-04) | OK | OK | OK (137/137) | OK | Blocked | none | Digital Asset Links domain verification on real host |
| `p1-notifications` | P1 (A8-04) | OK | OK | OK (137/137) | OK | Blocked | `android.permission.POST_NOTIFICATIONS` | live API 33+ notification shade & channel toggle test |
| `p1-connectivity` | P1 (A8-04) | OK | OK | OK (137/137) | OK | Blocked | `android.permission.ACCESS_NETWORK_STATE` | airplane-mode / Wi-Fi-to-cellular handoff test on device |
| `p2-camera-picker` | P2 (A8-05) | OK | OK | OK (137/137) | BLOCKED | Blocked | `android.permission.CAMERA` | androidx.camera:* Maven artifacts not cached offline; physical camera sensor hardware |
| `p2-location` | P2 (A8-06) | OK | OK | OK (137/137) | OK | Blocked | `android.permission.ACCESS_COARSE_LOCATION`, `android.permission.ACCESS_FINE_LOCATION` | physical GPS/network fix test |
| `p2-biometrics` | P2 (A8-06) | OK | OK | OK (137/137) | BLOCKED | Blocked | `android.permission.USE_BIOMETRIC` | androidx.biometric:biometric Maven artifact not cached offline; physical biometric sensor |
| `p2-sensors` | P2 (A8-06) | OK | OK | OK (137/137) | OK | Blocked | none | physical accelerometer/gyro hardware test |
| `p3-workmanager` | P3 (A8-07) | OK | OK | OK (137/137) | BLOCKED | Blocked | `android.permission.ACCESS_NETWORK_STATE`, `android.permission.RECEIVE_BOOT_COMPLETED`, `android.permission.WAKE_LOCK` | androidx.work:work-runtime-ktx Maven artifact not cached offline; real Doze/process-death reschedule |
| `p3-appwidget` | P3 (A8-07) | OK | OK | OK (137/137) | OK | Blocked | none | live launcher widget placement/resize test |
| `p4-billing` | P4 (A8-08) | OK | OK | OK (137/137) | BLOCKED | Blocked | `com.android.vending.BILLING` | com.android.billingclient:billing-ktx Maven artifact not cached offline; Google Play Console sandbox credentials |
| `p4-media` | P4 (A8-08) | OK | OK | OK (137/137) | OK | Blocked | none | physical Bluetooth/wired headset becoming-noisy test |

## Explicitly Unsupported Modes
- `core`: global Activity singleton; localized error string parsing; auto-reissue prompts/purchases/shares on restart
- `p0-lifecycle-insets-scheduler`: off-main-thread UI queue draining; post-destroy task submission
- `p0-ime`: unkeyed/stale-revision IME edits; logging unredacted sensitive field text
- `p0-storage`: path traversal / absolute paths; unbounded writes past quota
- `p0-clipboard`: background clipboard read/write; copying from sensitive fields
- `p0-permissions`: concurrent conflicting permission dialogs; auto-reissue after Activity recreation
- `p1-saf-share`: physical file paths / file:// URIs; unbounded stream reads; invalid UTF-8 strict reads
- `p1-intents-applinks`: unallowlisted schemes/hosts; raw untyped intent extras
- `p1-notifications`: posting on disabled channels without SETTINGS_REQUIRED; oversized payloads
- `p1-connectivity`: blocking synchronous reachability probes
- `p2-camera-picker`: background camera capture; leaking Surface or ImageProxy handles
- `p2-location`: background location updates (ACCESS_BACKGROUND_LOCATION excluded)
- `p2-biometrics`: background BiometricPrompt; localized error string classification
- `p2-sensors`: background sensor streaming; >50 Hz without HIGH_SAMPLING_RATE_SENSORS
- `p3-workmanager`: unversioned work descriptors; non-idempotent duplicate keys
- `p3-appwidget`: Activity or GPU renderer dependency inside AppWidget provider
- `p4-billing`: production SKU mutation when testModeOnly=true; auto-reissue on restart; implicit entitlement grant without verifier
- `p4-media`: playback after teardown/close; ignoring permanent audio focus loss
