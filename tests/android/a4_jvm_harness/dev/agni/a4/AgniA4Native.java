package dev.agni.a4;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Live JVM harness exercising generated JNI bindings + runtime/jni bridge under -Xcheck:jni.
 * Mirrors the exact Kotlin internal object bytecode contract (Spec §7.1):
 *   - non-@JvmStatic external fun -> instance native method (JNIEnv*, jobject, ...)
 *   - @JvmStatic external fun     -> static native method   (JNIEnv*, jclass, ...)
 */
public final class AgniA4Native {
    public static final AgniA4Native INSTANCE = new AgniA4Native();

    private AgniA4Native() {}

    // Instance native methods (matching default is_static=false)
    public native long nativeTotal(long qty, long priceCents);
    public native int nativeUtf8Len(String text);
    public native String nativeUtf8Echo(String text);
    public native String nativeUtf8ImeEcho(String text);
    public native long nativeByteSum(byte[] bytes);
    public native int nativeBufXor(ByteBuffer buffer, int key);
    public native boolean nativeInvert(boolean value);

    // Static native method (matching explicit is_static=true / @JvmStatic)
    public static native long nativeTotalChecked(long qty, long priceCents);
}
