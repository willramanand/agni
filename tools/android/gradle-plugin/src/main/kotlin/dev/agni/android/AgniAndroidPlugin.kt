package dev.agni.android

import com.android.build.api.variant.AndroidComponentsExtension
import com.android.build.api.variant.ApplicationAndroidComponentsExtension
import com.android.build.api.variant.LibraryAndroidComponentsExtension
import com.android.build.api.variant.Variant
import org.gradle.api.GradleException
import org.gradle.api.Plugin
import org.gradle.api.Project
import org.gradle.kotlin.dsl.create
import org.gradle.kotlin.dsl.register
import java.io.File

/**
 * First-party Agni Android Gradle Plugin.
 * Uses public AGP variant APIs exclusively; never scrapes console output.
 * Configuration-cache-safe, build-cache-friendly, isolated per-ABI roots.
 */
class AgniAndroidPlugin : Plugin<Project> {
    override fun apply(project: Project) {
        val ext = project.extensions.create<AgniAndroidExtension>("agniAndroid")
        ext.descriptor.convention(project.rootProject.layout.projectDirectory.file("android.toml"))

        val appExt = project.extensions.findByType(ApplicationAndroidComponentsExtension::class.java)
        val libExt = project.extensions.findByType(LibraryAndroidComponentsExtension::class.java)
        val androidComponents: AndroidComponentsExtension<*, *, *> = appExt ?: libExt
            ?: throw GradleException("dev.agni.android requires com.android.application or com.android.library")

        androidComponents.onVariants(androidComponents.selector().all()) { variant ->
            configureVariant(project, ext, variant)
        }
    }

    private fun configureVariant(project: Project, ext: AgniAndroidExtension, variant: Variant) {
        val descFile = ext.descriptor.get().asFile
        val desc = AgniAndroidDescriptor.parseFile(descFile)
        val varName = variant.name
        val capVar = varName.replaceFirstChar { it.uppercaseChar() }
        val isRelease = variant.buildType == "release"

        // Single authority & release ABI policy:
        // Release ALWAYS builds all configured ABIs and NEVER inherits debug single-ABI properties.
        val propAbis = project.providers.gradleProperty("agni.abis").orNull
            ?.split(',')?.map { it.trim() }?.filter { it.isNotEmpty() }
        val effectiveAbis: List<String> = if (isRelease) {
            if (propAbis != null && propAbis.toSet() != desc.abis.toSet()) {
                throw GradleException(
                    "Release variant '$varName' must include all configured ABIs ${desc.abis}; refusing narrowed ABIs $propAbis",
                )
            }
            desc.abis
        } else {
            val debugOverride = propAbis ?: ext.debugAbis.orNull?.takeIf { it.isNotEmpty() }
            if (debugOverride != null) {
                for (abi in debugOverride) {
                    if (abi !in desc.abis) {
                        throw GradleException("Debug ABI '$abi' is not declared in android.toml abis ${desc.abis}")
                    }
                }
                debugOverride
            } else {
                desc.abis
            }
        }

        val outBase = project.layout.buildDirectory.dir("agni")

        val resolveTask = project.tasks.register<ResolveAgniAndroidTask>("resolveAgniAndroid$capVar") {
            group = "agni"
            description = "Validate android.toml and resolve toolchain identity for $varName."
            descriptorFile.set(ext.descriptor)
            variantName.set(varName)
            releaseBuild.set(isRelease)
            selectedAbis.set(effectiveAbis)
            ndkRootPath.set(ext.ndkRoot)
            agniCompilerPath.set(ext.agniCompiler)
            resolvedConfigFile.set(outBase.map { it.file("resolved/$varName/resolved-config.json") })
        }

        val bindgenScriptDefault = ext.bindgenScript.orNull?.asFile
            ?: File(project.rootProject.projectDir, "tools/android/bindgen/agni_bindgen.py")
        val jniBridgeDefault = ext.jniBridgeSource.orNull?.asFile
            ?: File(project.rootProject.projectDir, "runtime/jni/agni_jni_bridge.c")
        val bindingsFile = desc.bindings?.let { File(descFile.parentFile, it) }
            ?: File(descFile.parentFile, "bindings.json")
        val headerFileProp = ext.prebuiltHeader.orNull?.asFile
            ?: File(descFile.parentFile, "include/${desc.libraryName}.h")
        val nativeSource = File(descFile.parentFile, desc.nativeLibrary)

        val bindgenTask = project.tasks.register<GenerateAgniBindingsTask>("generateAgniBindings$capVar") {
            group = "agni"
            description = "Generate typed Kotlin facade, JNI C adapter, version script, and R8 rules for $varName."
            resolvedConfigFile.set(resolveTask.flatMap { it.resolvedConfigFile })
            bindgenScript.set(bindgenScriptDefault)
            descriptorJson.set(bindingsFile)
            headerFile.set(headerFileProp)
            pythonExecutable.set(ext.pythonExecutable)
            kotlinOutDir.set(outBase.map { it.dir("bindgen/$varName/kotlin") })
            cOutDir.set(outBase.map { it.dir("bindgen/$varName/c") })
            versionScriptOut.set(outBase.map { it.file("bindgen/$varName/exports.map") })
            keepRulesOut.set(outBase.map { it.file("bindgen/$varName/keep.pro") })
            manifestOut.set(outBase.map { it.file("bindgen/$varName/binding-manifest.json") })
        }

        val veylTask = project.tasks.register<CompileVeylBundleTask>("compileVeylBundle$capVar") {
            group = "agni"
            description = "Compile Veyl UIX bundle for $varName (no-op for Kotlin host)."
            resolvedConfigFile.set(resolveTask.flatMap { it.resolvedConfigFile })
            if (ext.veylEntry.isPresent) veylEntry.set(ext.veylEntry)
            hostKind.set(desc.host)
            agniCompilerPath.set(ext.agniCompiler)
            bundleOutDir.set(outBase.map { it.dir("veyl/$varName") })
        }

        val soName = "lib${desc.libraryName}.so"
        // Per-ABI isolated task outputs (zero shared mutable @OutputDirectory across ABIs).
        val linkTaskByAbi = effectiveAbis.associateWith { abi ->
            val capAbi = abi.replace("-", "_").replaceFirstChar { it.uppercaseChar() }
            val buildNativeTask = project.tasks.register<BuildAgniNativeTask>("buildAgniNative$capVar$capAbi") {
                group = "agni"
                description = "Compile Agni native static library for $varName/$abi in isolated root."
                resolvedConfigFile.set(resolveTask.flatMap { it.resolvedConfigFile })
                nativeSourceFile.set(nativeSource)
                variantName.set(varName)
                this.abi.set(abi)
                minSdk.set(desc.minSdk)
                releaseBuild.set(isRelease)
                libraryName.set(desc.libraryName)
                maxJobs.set(ext.maxJobs)
                agniCompilerPath.set(ext.agniCompiler)
                ndkRootPath.set(ext.ndkRoot)
                runtimePackRoot.set(ext.runtimePackRoot)
                isolatedBuildRoot.set(outBase.map { it.dir("native/$varName/$abi") })
                staticArchiveOut.set(outBase.map { it.file("native/$varName/$abi/lib${desc.libraryName}.a") })
            }

            project.tasks.register<LinkAgniBridgeTask>("linkAgniBridge$capVar$capAbi") {
                group = "agni"
                description = "Link stripped and unstripped JNI bridge DSO for $varName/$abi in isolated dirs."
                dependsOn(veylTask)
                staticArchiveFile.set(buildNativeTask.flatMap { it.staticArchiveOut })
                generatedCSourceDir.set(bindgenTask.flatMap { it.cOutDir })
                versionScriptFile.set(bindgenTask.flatMap { it.versionScriptOut })
                jniBridgeSource.set(jniBridgeDefault)
                headerFile.set(headerFileProp)
                this.abi.set(abi)
                minSdk.set(desc.minSdk)
                releaseBuild.set(isRelease)
                libraryName.set(desc.libraryName)
                ndkRootPath.set(ext.ndkRoot)
                strippedOutDir.set(outBase.map { it.dir("bridge/$varName/$abi/stripped") })
                symbolsOutDir.set(outBase.map { it.dir("bridge/$varName/$abi/symbols") })
                strippedSoOut.set(outBase.map { it.file("bridge/$varName/$abi/stripped/$soName") })
                unstrippedSoOut.set(outBase.map { it.file("bridge/$varName/$abi/symbols/$soName") })
            }
        }

        val verifyTask = project.tasks.register<VerifyAgniNativeTask>("verifyAgniNative$capVar") {
            group = "agni"
            description = "Audit ELF headers, alignment, SONAME, DT_NEEDED, and symbol Build ID parity for $varName."
            linkTaskByAbi.forEach { (abi, taskProvider) ->
                val stripped = taskProvider.flatMap { it.strippedSoOut }
                val unstripped = taskProvider.flatMap { it.unstrippedSoOut }
                strippedSoByAbi.put(abi, stripped)
                unstrippedSoByAbi.put(abi, unstripped)
                strippedSoFiles.from(stripped)
                unstrippedSoFiles.from(unstripped)
            }
            expectedAbis.set(effectiveAbis)
            libraryName.set(desc.libraryName)
            ndkRootPath.set(ext.ndkRoot)
            verifiedJniLibsDir.set(outBase.map { it.dir("verified-jnilibs/$varName") })
            verifiedSymbolsDir.set(outBase.map { it.dir("verified-symbols/$varName") })
            verificationReportFile.set(outBase.map { it.file("verify/$varName/elf-report.json") })
        }

        val recordTask = project.tasks.register<RecordAgniArtifactsTask>("recordAgniArtifacts$capVar") {
            group = "agni"
            description = "Record SHA-256 digests and symbol pairs for $varName."
            resolvedConfigFile.set(resolveTask.flatMap { it.resolvedConfigFile })
            bindingManifestFile.set(bindgenTask.flatMap { it.manifestOut })
            verificationReportFile.set(verifyTask.flatMap { it.verificationReportFile })
            jniLibsRootDir.set(verifyTask.flatMap { it.verifiedJniLibsDir })
            symbolsRootDir.set(verifyTask.flatMap { it.verifiedSymbolsDir })
            artifactManifestFile.set(outBase.map { it.file("artifacts/$varName/artifact-manifest.json") })
        }

        // Register generated Kotlin sources via variant.sources.java so both KGP and AGP sourceJar see them exactly once.
        variant.sources.java?.addGeneratedSourceDirectory(bindgenTask, GenerateAgniBindingsTask::kotlinOutDir)
        variant.sources.jniLibs?.addGeneratedSourceDirectory(verifyTask, VerifyAgniNativeTask::verifiedJniLibsDir)
        variant.proguardFiles.add(bindgenTask.flatMap { it.keepRulesOut })

        // Ensure artifact recording runs after packaging verification.
        project.tasks.matching { it.name == "assemble$capVar" || it.name == "bundle$capVar" }.configureEach {
            dependsOn(recordTask)
        }
    }
}
