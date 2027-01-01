package dev.agni.android

import org.gradle.api.DefaultTask
import org.gradle.api.GradleException
import org.gradle.api.file.ConfigurableFileCollection
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.ListProperty
import org.gradle.api.provider.MapProperty
import org.gradle.api.provider.Property
import org.gradle.api.tasks.CacheableTask
import org.gradle.api.tasks.Input
import org.gradle.api.tasks.InputDirectory
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.InputFiles
import org.gradle.api.tasks.Internal
import org.gradle.api.tasks.Optional
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.OutputFile
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction
import org.gradle.process.ExecOperations
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import javax.inject.Inject

internal object AgniToolchain {
    val ALLOWED_NEEDED_LIBS = setOf(
        "libc.so",
        "libm.so",
        "libdl.so",
        "liblog.so",
        "libandroid.so",
        "libvulkan.so",
        "libEGL.so",
        "libGLESv2.so",
        "libGLESv3.so",
        "libjnigraphics.so",
        "libaaudio.so",
        "libOpenSLES.so",
        "libz.so",
    )

    fun isWindows(): Boolean = System.getProperty("os.name").lowercase().contains("win")

    fun resolveExecutable(explicit: String, envVar: String, names: List<String>): String? {
        if (explicit.isNotBlank() && (File(explicit).isFile || File(explicit).exists())) return explicit
        val fromEnv = System.getenv(envVar)
        if (!fromEnv.isNullOrBlank() && (File(fromEnv).isFile || File(fromEnv).exists())) return fromEnv
        val pathEnv = System.getenv("PATH") ?: return null
        val sep = if (isWindows()) ";" else ":"
        for (dir in pathEnv.split(sep)) {
            if (dir.isBlank()) continue
            for (name in names) {
                val cand = File(dir, name)
                if (cand.isFile || cand.exists()) return cand.absolutePath
            }
        }
        return null
    }

    fun resolveNdkRoot(explicit: String): File? {
        if (explicit.isNotBlank()) return File(explicit).takeIf { it.isDirectory }
        for (env in listOf("AGNI_ANDROID_NDK", "ANDROID_NDK_HOME", "ANDROID_NDK_ROOT")) {
            val v = System.getenv(env)
            if (!v.isNullOrBlank() && File(v).isDirectory) return File(v)
        }
        for (sdkEnv in listOf("ANDROID_HOME", "ANDROID_SDK_ROOT")) {
            val sdk = System.getenv(sdkEnv)
            if (!sdk.isNullOrBlank()) {
                val ndkParent = File(sdk, "ndk")
                if (ndkParent.isDirectory) {
                    val latest = ndkParent.listFiles()?.filter { it.isDirectory }?.maxByOrNull { it.name }
                    if (latest != null) return latest
                }
            }
        }
        return null
    }

    fun ndkLlvmBin(ndkRoot: File): File {
        val prebuilt = File(ndkRoot, "toolchains/llvm/prebuilt")
        val host = if (isWindows()) "windows-x86_64" else "linux-x86_64"
        val preferred = File(prebuilt, "$host/bin")
        if (preferred.isDirectory) return preferred
        val fallback = prebuilt.listFiles()?.firstOrNull { File(it, "bin").isDirectory }
        return if (fallback != null) File(fallback, "bin") else preferred
    }

    fun ndkClang(ndkRoot: File): File {
        val name = if (isWindows()) "clang.exe" else "clang"
        return File(ndkLlvmBin(ndkRoot), name)
    }

    fun ndkTool(ndkRoot: File, base: String): File {
        val name = if (isWindows()) "$base.exe" else base
        return File(ndkLlvmBin(ndkRoot), name)
    }

    fun abiToTargetTriple(abi: String, apiLevel: Int): String = when (abi) {
        "arm64-v8a" -> "aarch64-linux-android$apiLevel"
        "x86_64" -> "x86_64-linux-android$apiLevel"
        else -> throw GradleException("Unsupported Android ABI: $abi")
    }

    fun abiToAgniProfile(abi: String): String = when (abi) {
        "arm64-v8a" -> "android-arm64"
        "x86_64" -> "android-x64"
        else -> throw GradleException("Unsupported Android ABI: $abi")
    }

    fun abiToElfMachine(abi: String): Int = when (abi) {
        "arm64-v8a" -> 183
        "x86_64" -> 62
        else -> throw GradleException("Unsupported Android ABI: $abi")
    }

    fun readNdkRevision(ndkRoot: File): String {
        val props = File(ndkRoot, "source.properties")
        if (!props.isFile) return "unknown"
        return props.readLines()
            .firstOrNull { it.trim().startsWith("Pkg.Revision") }
            ?.substringAfter('=')
            ?.trim()
            ?: "unknown"
    }

    fun pythonExe(explicit: String): String {
        val found = resolveExecutable(
            explicit,
            "AGNI_PYTHON",
            if (isWindows()) listOf("python3.exe", "python.exe") else listOf("python3", "python"),
        )
        if (found != null) return found
        if (explicit.isNotBlank()) return explicit
        val envPy = System.getenv("AGNI_PYTHON")
        if (!envPy.isNullOrBlank()) return envPy
        return if (isWindows()) "python" else "python3"
    }
}

@CacheableTask
abstract class ResolveAgniAndroidTask : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val descriptorFile: RegularFileProperty

    @get:Input
    abstract val variantName: Property<String>

    @get:Input
    abstract val releaseBuild: Property<Boolean>

    @get:Input
    abstract val selectedAbis: ListProperty<String>

    @get:Input
    abstract val ndkRootPath: Property<String>

    @get:Input
    abstract val agniCompilerPath: Property<String>

    @get:OutputFile
    abstract val resolvedConfigFile: RegularFileProperty

    @TaskAction
    fun resolve() {
        val desc = AgniAndroidDescriptor.parseFile(descriptorFile.get().asFile)
        val abis = selectedAbis.get()
        if (releaseBuild.get()) {
            val missing = desc.abis.filterNot { it in abis }
            if (missing.isNotEmpty()) {
                throw GradleException(
                    "Release variant '${variantName.get()}' must include all configured ABIs ${desc.abis}; missing $missing",
                )
            }
        }
        val ndk = AgniToolchain.resolveNdkRoot(ndkRootPath.get())
        val ndkRev = ndk?.let(AgniToolchain::readNdkRevision) ?: "missing"
        val out = resolvedConfigFile.get().asFile
        out.parentFile.mkdirs()
        val json = buildString {
            append("{\n")
            append("  \"schema\": 1,\n")
            append("  \"variant\": ${AgniAndroidDescriptor.jsonStr(variantName.get())},\n")
            append("  \"is_release\": ${releaseBuild.get()},\n")
            append("  \"effective_abis\": [${abis.joinToString(", ") { AgniAndroidDescriptor.jsonStr(it) }}],\n")
            append("  \"ndk_revision\": ${AgniAndroidDescriptor.jsonStr(ndkRev)},\n")
            append("  \"ndk_present\": ${ndk != null},\n")
            append("  \"agni_compiler_configured\": ${agniCompilerPath.get().isNotBlank()},\n")
            append("  \"descriptor\": ${desc.toJson().trim().replace("\n", "\n  ")}\n")
            append("}\n")
        }
        out.writeText(json, Charsets.UTF_8)
    }
}

@CacheableTask
abstract class GenerateAgniBindingsTask @Inject constructor(
    private val execOps: ExecOperations,
) : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val resolvedConfigFile: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val bindgenScript: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val descriptorJson: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val headerFile: RegularFileProperty

    @get:Input
    abstract val pythonExecutable: Property<String>

    @get:OutputDirectory
    abstract val kotlinOutDir: DirectoryProperty

    @get:OutputDirectory
    abstract val cOutDir: DirectoryProperty

    @get:OutputFile
    abstract val versionScriptOut: RegularFileProperty

    @get:OutputFile
    abstract val keepRulesOut: RegularFileProperty

    @get:OutputFile
    abstract val manifestOut: RegularFileProperty

    @TaskAction
    fun generate() {
        val py = AgniToolchain.pythonExe(pythonExecutable.get())
        val kotlinDir = kotlinOutDir.get().asFile
        val cDir = cOutDir.get().asFile
        kotlinDir.mkdirs()
        cDir.mkdirs()
        versionScriptOut.get().asFile.parentFile.mkdirs()
        keepRulesOut.get().asFile.parentFile.mkdirs()
        manifestOut.get().asFile.parentFile.mkdirs()

        val result = execOps.exec {
            commandLine(
                py,
                bindgenScript.get().asFile.absolutePath,
                "--descriptor", descriptorJson.get().asFile.absolutePath,
                "--header", headerFile.get().asFile.absolutePath,
                "--kotlin-out", kotlinDir.absolutePath,
                "--c-out", cDir.absolutePath,
                "--version-script-out", versionScriptOut.get().asFile.absolutePath,
                "--keep-rules-out", keepRulesOut.get().asFile.absolutePath,
                "--manifest-out", manifestOut.get().asFile.absolutePath,
            )
            environment("PYTHONDONTWRITEBYTECODE", "1")
        }
        result.assertNormalExitValue()
    }
}

@CacheableTask
abstract class CompileVeylBundleTask @Inject constructor(
    private val execOps: ExecOperations,
) : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val resolvedConfigFile: RegularFileProperty

    @get:InputFile
    @get:Optional
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val veylEntry: RegularFileProperty

    @get:Input
    abstract val hostKind: Property<String>

    @get:Input
    abstract val agniCompilerPath: Property<String>

    @get:OutputDirectory
    abstract val bundleOutDir: DirectoryProperty

    @TaskAction
    fun compile() {
        val outDir = bundleOutDir.get().asFile
        outDir.mkdirs()
        val marker = File(outDir, "veyl-bundle-manifest.json")
        if (hostKind.get() != "veyl") {
            marker.writeText("{\"schema\":1,\"host\":\"kotlin\",\"bundle_enabled\":false}\n", Charsets.UTF_8)
            return
        }
        if (!veylEntry.isPresent) {
            throw GradleException("host = \"veyl\" requires agniAndroid.veylEntry to be set")
        }
        val agni = AgniToolchain.resolveExecutable(
            agniCompilerPath.get(),
            "AGNI_BIN",
            if (AgniToolchain.isWindows()) listOf("agni.exe") else listOf("agni"),
        ) ?: throw GradleException("Agni compiler not found for compileVeylBundle")
        val entry = veylEntry.get().asFile
        execOps.exec {
            commandLine(agni, "build", "--emit=obj", "--emit-dir", outDir.absolutePath, entry.absolutePath)
            environment("AGNI_DAEMON", "0")
        }.assertNormalExitValue()
        marker.writeText(
            "{\"schema\":1,\"host\":\"veyl\",\"bundle_enabled\":true,\"entry\":${AgniAndroidDescriptor.jsonStr(entry.name)}}\n",
            Charsets.UTF_8,
        )
    }
}

@CacheableTask
abstract class BuildAgniNativeTask @Inject constructor(
    private val execOps: ExecOperations,
) : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val resolvedConfigFile: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val nativeSourceFile: RegularFileProperty

    @get:Input
    abstract val variantName: Property<String>

    @get:Input
    abstract val abi: Property<String>

    @get:Input
    abstract val minSdk: Property<Int>

    @get:Input
    abstract val releaseBuild: Property<Boolean>

    @get:Input
    abstract val libraryName: Property<String>

    @get:Input
    abstract val maxJobs: Property<Int>

    @get:Input
    abstract val agniCompilerPath: Property<String>

    @get:Input
    abstract val ndkRootPath: Property<String>

    @get:Input
    abstract val runtimePackRoot: Property<String>

    @get:OutputDirectory
    abstract val isolatedBuildRoot: DirectoryProperty

    @get:OutputFile
    abstract val staticArchiveOut: RegularFileProperty

    @TaskAction
    fun buildNative() {
        val outRoot = isolatedBuildRoot.get().asFile
        outRoot.mkdirs()
        val archive = staticArchiveOut.get().asFile
        archive.parentFile.mkdirs()

        val agni = AgniToolchain.resolveExecutable(
            agniCompilerPath.get(),
            "AGNI_BIN",
            if (AgniToolchain.isWindows()) listOf("agni.exe") else listOf("agni"),
        ) ?: throw GradleException("Agni compiler not found (set agniAndroid.agniCompiler or AGNI_BIN)")
        val ndk = AgniToolchain.resolveNdkRoot(ndkRootPath.get())
            ?: throw GradleException("Android NDK not found (set agniAndroid.ndkRoot or AGNI_ANDROID_NDK)")

        val jobs = maxJobs.get().coerceIn(1, 16)
        val profile = AgniToolchain.abiToAgniProfile(abi.get())
        val rt = runtimePackRoot.get()
        val resolvedPack = when {
            rt.isNotBlank() && File(rt, "target-sdk.json").isFile -> rt
            rt.isNotBlank() && File(rt, "$profile/target-sdk.json").isFile -> File(rt, profile).absolutePath
            else -> ""
        }
        val hasTargetSdkManifest = resolvedPack.isNotBlank()
        if (hasTargetSdkManifest) {
            val args = mutableListOf(
                agni,
                "build",
                nativeSourceFile.get().asFile.absolutePath,
                "--target", profile,
                "--android-api", minSdk.get().toString(),
                "--lib", "static",
                "-j", jobs.toString(),
                "--target-sdk", resolvedPack,
                "-o", archive.absolutePath,
            )
            if (releaseBuild.get()) {
                args.add("--release")
            }
            execOps.exec {
                commandLine(args)
                environment("AGNI_DAEMON", "0")
                environment("AGNI_ANDROID_NDK", ndk.absolutePath)
            }.assertNormalExitValue()
        } else {
            // Emit real ELF64 object via Agni LLVM backend into isolated ABI root, then pack deterministically with NDK llvm-ar.
            val args = mutableListOf(
                agni,
                "check",
                nativeSourceFile.get().asFile.absolutePath,
                "--target", AgniToolchain.abiToAgniProfile(abi.get()),
                "--android-api", minSdk.get().toString(),
                "--emit=obj",
                "--emit-dir", outRoot.absolutePath,
                "-j", jobs.toString(),
            )
            if (releaseBuild.get()) {
                args.add("--release")
            }
            execOps.exec {
                commandLine(args)
                environment("AGNI_DAEMON", "0")
                environment("AGNI_ANDROID_NDK", ndk.absolutePath)
            }.assertNormalExitValue()

            val objFiles = outRoot.walkTopDown().filter { it.isFile && (it.extension == "o" || it.extension == "obj") }.sortedBy { it.path }.toList()
            if (objFiles.isEmpty()) {
                throw GradleException("No object files emitted by agni in ${outRoot.absolutePath}")
            }
            val ar = AgniToolchain.ndkTool(ndk, "llvm-ar")
            if (!ar.isFile) throw GradleException("NDK llvm-ar not found: ${ar.absolutePath}")
            archive.delete()
            execOps.exec {
                commandLine(listOf(ar.absolutePath, "rcsD", archive.absolutePath) + objFiles.map { it.absolutePath })
            }.assertNormalExitValue()
        }
    }
}

@CacheableTask
abstract class LinkAgniBridgeTask @Inject constructor(
    private val execOps: ExecOperations,
) : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val staticArchiveFile: RegularFileProperty

    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val generatedCSourceDir: DirectoryProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val versionScriptFile: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val jniBridgeSource: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val headerFile: RegularFileProperty

    @get:Input
    abstract val abi: Property<String>

    @get:Input
    abstract val minSdk: Property<Int>

    @get:Input
    abstract val releaseBuild: Property<Boolean>

    @get:Input
    abstract val libraryName: Property<String>

    @get:Input
    abstract val ndkRootPath: Property<String>

    // Per-ABI isolated output directories (zero overlap across concurrent ABI tasks).
    @get:OutputDirectory
    abstract val strippedOutDir: DirectoryProperty

    @get:OutputDirectory
    abstract val symbolsOutDir: DirectoryProperty

    @get:OutputFile
    abstract val strippedSoOut: RegularFileProperty

    @get:OutputFile
    abstract val unstrippedSoOut: RegularFileProperty

    @TaskAction
    fun linkBridge() {
        val ndk = AgniToolchain.resolveNdkRoot(ndkRootPath.get())
            ?: throw GradleException("Android NDK not found (set agniAndroid.ndkRoot or AGNI_ANDROID_NDK)")
        val clang = AgniToolchain.ndkClang(ndk)
        val strip = AgniToolchain.ndkTool(ndk, "llvm-strip")
        if (!clang.isFile) throw GradleException("NDK clang not found: ${clang.absolutePath}")
        if (!strip.isFile) throw GradleException("NDK llvm-strip not found: ${strip.absolutePath}")

        val abiName = abi.get()
        val soName = "lib${libraryName.get()}.so"
        strippedOutDir.get().asFile.mkdirs()
        symbolsOutDir.get().asFile.mkdirs()
        val unstrippedSo = unstrippedSoOut.get().asFile
        val strippedSo = strippedSoOut.get().asFile
        unstrippedSo.parentFile.mkdirs()
        strippedSo.parentFile.mkdirs()

        val cFiles = generatedCSourceDir.get().asFile.walkTopDown()
            .filter { it.isFile && it.extension == "c" }
            .sortedBy { it.absolutePath }
            .toList()
        if (cFiles.isEmpty()) {
            throw GradleException("No generated JNI C adapter sources found in ${generatedCSourceDir.get().asFile}")
        }

        val bridgeSrc = jniBridgeSource.get().asFile
        val headerDir = headerFile.get().asFile.parentFile
        val cmd = mutableListOf(
            clang.absolutePath,
            "--target=${AgniToolchain.abiToTargetTriple(abiName, minSdk.get())}",
            "-shared",
            "-fPIC",
            "-fvisibility=hidden",
            "-g",
            if (releaseBuild.get()) "-O2" else "-O0",
            "-I", bridgeSrc.parentFile.absolutePath,
            "-I", headerDir.absolutePath,
            "-o", unstrippedSo.absolutePath,
        )
        cmd.add(bridgeSrc.absolutePath)
        cmd.addAll(cFiles.map { it.absolutePath })
        cmd.add(staticArchiveFile.get().asFile.absolutePath)
        cmd.addAll(
            listOf(
                "-Wl,-soname,$soName",
                "-Wl,-z,defs",
                "-Wl,-z,max-page-size=16384",
                "-Wl,--build-id=sha1",
                "-Wl,--version-script=${versionScriptFile.get().asFile.absolutePath}",
                "-llog",
                "-landroid",
            ),
        )

        execOps.exec {
            commandLine(cmd)
            environment("AGNI_DAEMON", "0")
        }.assertNormalExitValue()

        execOps.exec {
            commandLine(strip.absolutePath, "--strip-unneeded", "-o", strippedSo.absolutePath, unstrippedSo.absolutePath)
        }.assertNormalExitValue()
    }
}

@CacheableTask
abstract class VerifyAgniNativeTask @Inject constructor(
    private val execOps: ExecOperations,
) : DefaultTask() {
    @get:Internal
    abstract val strippedSoByAbi: MapProperty<String, org.gradle.api.file.RegularFile>

    @get:Internal
    abstract val unstrippedSoByAbi: MapProperty<String, org.gradle.api.file.RegularFile>

    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val strippedSoFiles: ConfigurableFileCollection

    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val unstrippedSoFiles: ConfigurableFileCollection

    @get:Input
    abstract val expectedAbis: ListProperty<String>

    @get:Input
    abstract val libraryName: Property<String>

    @get:Input
    abstract val ndkRootPath: Property<String>

    @get:OutputDirectory
    abstract val verifiedJniLibsDir: DirectoryProperty

    @get:OutputDirectory
    abstract val verifiedSymbolsDir: DirectoryProperty

    @get:OutputFile
    abstract val verificationReportFile: RegularFileProperty

    private fun readElfDynamicAndBuildId(readelf: File, so: File): Pair<String, String> {
        val stdout = ByteArrayOutputStream()
        execOps.exec {
            commandLine(readelf.absolutePath, "-d", "-n", "--version-info", so.absolutePath)
            standardOutput = stdout
        }.assertNormalExitValue()
        val out = stdout.toString(Charsets.UTF_8)
        val bid = Regex("Build ID:\\s*([0-9a-fA-F]+)").find(out)?.groupValues?.get(1)?.lowercase()
            ?: throw GradleException("Missing GNU Build ID in ${so.absolutePath}")
        return out to bid
    }

    @TaskAction
    fun verify() {
        val ndk = AgniToolchain.resolveNdkRoot(ndkRootPath.get())
            ?: throw GradleException("Android NDK not found for verifyAgniNative")
        val readelf = AgniToolchain.ndkTool(ndk, "llvm-readelf")
        if (!readelf.isFile) throw GradleException("llvm-readelf not found: ${readelf.absolutePath}")

        val verifiedRoot = verifiedJniLibsDir.get().asFile
        val symbolsRoot = verifiedSymbolsDir.get().asFile
        verifiedRoot.deleteRecursively()
        symbolsRoot.deleteRecursively()
        verifiedRoot.mkdirs()
        symbolsRoot.mkdirs()

        val strippedMap = strippedSoByAbi.get()
        val unstrippedMap = unstrippedSoByAbi.get()
        val soName = "lib${libraryName.get()}.so"
        val entries = mutableListOf<String>()

        for (abi in expectedAbis.get().sorted()) {
            val so = strippedMap[abi]?.asFile
                ?: throw GradleException("Missing stripped native library output for ABI $abi")
            val symSo = unstrippedMap[abi]?.asFile
                ?: throw GradleException("Missing unstripped symbol library output for ABI $abi")
            if (!so.isFile) throw GradleException("Missing built native library for ABI $abi: ${so.absolutePath}")
            if (!symSo.isFile) throw GradleException("Missing unstripped symbol library for ABI $abi: ${symSo.absolutePath}")

            val raw = so.readBytes()
            if (raw.size < 64 || raw[0] != 0x7f.toByte() || raw[1] != 'E'.code.toByte() || raw[2] != 'L'.code.toByte() || raw[3] != 'F'.code.toByte()) {
                throw GradleException("Not an ELF file: ${so.absolutePath}")
            }
            val bb = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
            val eType = bb.getShort(16).toInt() and 0xFFFF
            val eMachine = bb.getShort(18).toInt() and 0xFFFF
            if (eType != 3) throw GradleException("Expected ET_DYN for ${so.name}, got $eType")
            val expMach = AgniToolchain.abiToElfMachine(abi)
            if (eMachine != expMach) throw GradleException("ELF machine mismatch for $abi: expected $expMach, got $eMachine")

            val ePhoff = bb.getLong(32).toInt()
            val ePhentsize = bb.getShort(54).toInt() and 0xFFFF
            val ePhnum = bb.getShort(56).toInt() and 0xFFFF
            var minAlign = Long.MAX_VALUE
            for (i in 0 until ePhnum) {
                val off = ePhoff + i * ePhentsize
                val pType = bb.getInt(off)
                if (pType == 3) throw GradleException("PT_INTERP forbidden in ${so.absolutePath}")
                if (pType == 1) {
                    val pAlign = bb.getLong(off + 48)
                    if (pAlign < minAlign) minAlign = pAlign
                }
            }
            if (minAlign == Long.MAX_VALUE || minAlign < 16384L) {
                throw GradleException("PT_LOAD alignment $minAlign < 16384 in ${so.absolutePath}")
            }

            val (readelfOut, buildId) = readElfDynamicAndBuildId(readelf, so)
            if (readelfOut.contains("TEXTREL")) throw GradleException("DT_TEXTREL forbidden in ${so.absolutePath}")
            if (readelfOut.contains("(RPATH)") || readelfOut.contains("(RUNPATH)")) {
                throw GradleException("RPATH/RUNPATH forbidden in ${so.absolutePath}")
            }
            if (readelfOut.contains("GLIBC_")) throw GradleException("GLIBC_ symbol dependency forbidden in ${so.absolutePath}")

            // Verify SONAME matches approved lib<name>.so.
            val soname = Regex("\\(SONAME\\).*\\[([^\\]]+)\\]").find(readelfOut)?.groupValues?.get(1)
                ?: throw GradleException("Missing DT_SONAME in ${so.absolutePath}")
            if (soname != soName) {
                throw GradleException("DT_SONAME mismatch in ${so.absolutePath}: expected '$soName', got '$soname'")
            }

            // Enforce DT_NEEDED allowlist.
            val needed = Regex("\\(NEEDED\\).*\\[([^\\]]+)\\]").findAll(readelfOut).map { it.groupValues[1] }.toList()
            for (dep in needed) {
                if (dep !in AgniToolchain.ALLOWED_NEEDED_LIBS && !dep.startsWith("libagni_")) {
                    throw GradleException("Disallowed DT_NEEDED library '$dep' in ${so.absolutePath}")
                }
            }

            // Verify unstripped symbol DSO shares the exact same GNU Build ID.
            val (_, symBuildId) = readElfDynamicAndBuildId(readelf, symSo)
            if (buildId != symBuildId) {
                throw GradleException(
                    "Build ID mismatch for $abi: stripped=$buildId unstripped=$symBuildId",
                )
            }

            val sha = AgniAndroidDescriptor.sha256Hex(raw)
            val dest = File(verifiedRoot, "$abi/$soName")
            dest.parentFile.mkdirs()
            so.copyTo(dest, overwrite = true)
            val symDest = File(symbolsRoot, "$abi/$soName")
            symDest.parentFile.mkdirs()
            symSo.copyTo(symDest, overwrite = true)

            val neededJson = needed.joinToString(", ") { AgniAndroidDescriptor.jsonStr(it) }
            entries.add(
                "    {\"abi\": ${AgniAndroidDescriptor.jsonStr(abi)}, \"file\": ${AgniAndroidDescriptor.jsonStr(soName)}, \"soname\": ${AgniAndroidDescriptor.jsonStr(soname)}, \"needed\": [$neededJson], \"sha256\": ${AgniAndroidDescriptor.jsonStr(sha)}, \"build_id\": ${AgniAndroidDescriptor.jsonStr(buildId)}, \"symbol_build_id\": ${AgniAndroidDescriptor.jsonStr(symBuildId)}, \"min_pt_load_align\": $minAlign}",
            )
        }

        val out = verificationReportFile.get().asFile
        out.parentFile.mkdirs()
        out.writeText("{\n  \"schema\": 1,\n  \"ok\": true,\n  \"libraries\": [\n${entries.joinToString(",\n")}\n  ]\n}\n", Charsets.UTF_8)
    }
}

@CacheableTask
abstract class RecordAgniArtifactsTask : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val resolvedConfigFile: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val bindingManifestFile: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val verificationReportFile: RegularFileProperty

    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val jniLibsRootDir: DirectoryProperty

    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val symbolsRootDir: DirectoryProperty

    @get:OutputFile
    abstract val artifactManifestFile: RegularFileProperty

    @TaskAction
    fun record() {
        val stripped = jniLibsRootDir.get().asFile.walkTopDown().filter { it.isFile && it.extension == "so" }.sortedBy { it.path }.toList()
        val unstripped = symbolsRootDir.get().asFile.walkTopDown().filter { it.isFile && it.extension == "so" }.sortedBy { it.path }.toList()

        val strippedEntries = stripped.map { f ->
            val rel = f.relativeTo(jniLibsRootDir.get().asFile).invariantSeparatorsPath
            "    {\"path\": ${AgniAndroidDescriptor.jsonStr(rel)}, \"sha256\": ${AgniAndroidDescriptor.jsonStr(AgniAndroidDescriptor.sha256Hex(f.readBytes()))}, \"bytes\": ${f.length()}}"
        }
        val symbolEntries = unstripped.map { f ->
            val rel = f.relativeTo(symbolsRootDir.get().asFile).invariantSeparatorsPath
            "    {\"path\": ${AgniAndroidDescriptor.jsonStr(rel)}, \"sha256\": ${AgniAndroidDescriptor.jsonStr(AgniAndroidDescriptor.sha256Hex(f.readBytes()))}, \"bytes\": ${f.length()}}"
        }
        val cfgSha = AgniAndroidDescriptor.sha256Hex(resolvedConfigFile.get().asFile.readBytes())
        val bindSha = AgniAndroidDescriptor.sha256Hex(bindingManifestFile.get().asFile.readBytes())
        val verifySha = AgniAndroidDescriptor.sha256Hex(verificationReportFile.get().asFile.readBytes())

        val out = artifactManifestFile.get().asFile
        out.parentFile.mkdirs()
        out.writeText(
            buildString {
                append("{\n")
                append("  \"schema\": 1,\n")
                append("  \"resolved_config_sha256\": ${AgniAndroidDescriptor.jsonStr(cfgSha)},\n")
                append("  \"binding_manifest_sha256\": ${AgniAndroidDescriptor.jsonStr(bindSha)},\n")
                append("  \"verification_report_sha256\": ${AgniAndroidDescriptor.jsonStr(verifySha)},\n")
                append("  \"packaged_libraries\": [\n${strippedEntries.joinToString(",\n")}\n  ],\n")
                append("  \"symbol_libraries\": [\n${symbolEntries.joinToString(",\n")}\n  ]\n")
                append("}\n")
            },
            Charsets.UTF_8,
        )
    }
}
