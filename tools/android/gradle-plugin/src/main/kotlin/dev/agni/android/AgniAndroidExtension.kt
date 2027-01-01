package dev.agni.android

import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.ListProperty
import org.gradle.api.provider.Property

/**
 * DSL extension for configuring the Agni Android plugin.
 * Single authority: identity, ABIs, host, and services come from android.toml.
 */
abstract class AgniAndroidExtension {
    /** Path to the project's single-authority android.toml descriptor. */
    abstract val descriptor: RegularFileProperty

    /** Optional explicit path to the Agni compiler executable (defaults to AGNI_BIN or PATH). */
    abstract val agniCompiler: Property<String>

    /** Optional explicit path to the Android NDK root (defaults to AGNI_ANDROID_NDK or ANDROID_HOME/ndk). */
    abstract val ndkRoot: Property<String>

    /** Optional explicit path to the Agni Android runtime pack directory. */
    abstract val runtimePackRoot: Property<String>

    /** Optional explicit path to tools/android/bindgen/agni_bindgen.py. */
    abstract val bindgenScript: RegularFileProperty

    /** Optional explicit path to runtime/jni/agni_jni_bridge.c. */
    abstract val jniBridgeSource: RegularFileProperty

    /** Optional pre-generated C header if not emitted by agniCompiler. */
    abstract val prebuiltHeader: RegularFileProperty

    /** Optional Python 3 executable path (defaults to python3 / python on PATH). */
    abstract val pythonExecutable: Property<String>

    /** Bounded parallel jobs for native Agni/Clang compilation per ABI task (default: 4). */
    abstract val maxJobs: Property<Int>

    /** Optional debug-only ABI restriction (ignored and rejected for release variants). */
    abstract val debugAbis: ListProperty<String>

    /** Optional path to Veyl UIX entry source when host == "veyl". */
    abstract val veylEntry: RegularFileProperty

    /** Enable strict ELF verification (default: true). */
    abstract val verifyNative: Property<Boolean>

    init {
        maxJobs.convention(4)
        verifyNative.convention(true)
        agniCompiler.convention("")
        ndkRoot.convention("")
        runtimePackRoot.convention("")
        pythonExecutable.convention("")
    }
}
