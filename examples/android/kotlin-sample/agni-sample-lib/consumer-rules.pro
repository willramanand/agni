# Consumer ProGuard/R8 rules bundled inside the published AAR.
# Ensures JNI-registered methods survive release minification in downstream apps.
-keep class dev.agni.sample.AgniNative { *; }
-keep class dev.agni.sample.lib.AgniSampleLib { public *; }
