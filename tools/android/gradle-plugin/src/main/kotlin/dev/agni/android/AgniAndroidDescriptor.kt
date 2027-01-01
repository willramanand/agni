package dev.agni.android

import org.gradle.api.GradleException
import java.io.File
import java.io.Serializable
import java.security.MessageDigest

/**
 * Parsed and strictly validated android.toml descriptor.
 * Mirrors src/cli/AndroidCommand.cpp validation rules 1:1.
 */
data class AgniAndroidDescriptor(
    val appId: String,
    val namespace: String,
    val name: String,
    val libraryName: String,
    val versionCode: Int,
    val versionName: String,
    val minSdk: Int,
    val targetSdk: Int?,
    val compileSdk: Int?,
    val abis: List<String>,
    val host: String,
    val moduleType: String,
    val nativeLibrary: String,
    val bindings: String?,
    val enabledServices: List<String>,
    val descriptorSha256: String,
) : Serializable {
    fun toJson(): String {
        val sb = StringBuilder()
        sb.append("{\n")
        sb.append("  \"schema\": 1,\n")
        sb.append("  \"app_id\": ${jsonStr(appId)},\n")
        sb.append("  \"namespace\": ${jsonStr(namespace)},\n")
        sb.append("  \"name\": ${jsonStr(name)},\n")
        sb.append("  \"library_name\": ${jsonStr(libraryName)},\n")
        sb.append("  \"version_code\": $versionCode,\n")
        sb.append("  \"version_name\": ${jsonStr(versionName)},\n")
        sb.append("  \"min_sdk\": $minSdk,\n")
        sb.append("  \"target_sdk\": ${targetSdk ?: "null"},\n")
        sb.append("  \"compile_sdk\": ${compileSdk ?: "null"},\n")
        sb.append("  \"abis\": [${abis.joinToString(", ") { jsonStr(it) }}],\n")
        sb.append("  \"host\": ${jsonStr(host)},\n")
        sb.append("  \"module_type\": ${jsonStr(moduleType)},\n")
        sb.append("  \"native_library\": ${jsonStr(nativeLibrary)},\n")
        sb.append("  \"bindings\": ${if (bindings != null) jsonStr(bindings) else "null"},\n")
        sb.append("  \"enabled_services\": [${enabledServices.joinToString(", ") { jsonStr(it) }}],\n")
        sb.append("  \"descriptor_sha256\": ${jsonStr(descriptorSha256)}\n")
        sb.append("}\n")
        return sb.toString()
    }

    companion object {
        private val SUPPORTED_ABIS = setOf("arm64-v8a", "x86_64")
        private val ALLOWED_SERVICES = setOf(
            "p0.lifecycle", "p0.storage", "p0.ime", "p0.clipboard", "p0.permissions",
            "p1.documents", "p1.share", "p1.intents", "p1.notifications", "p1.connectivity",
            "p2.photo_picker", "p2.camera", "p2.location", "p2.biometric", "p2.sensors",
            "p3.work", "p3.widget", "p4.billing", "p4.media",
        )
        private val FORBIDDEN_KEYS = setOf(
            "sdk_dir", "ndk_dir", "android_sdk", "android_ndk", "local_sdk", "local_ndk",
            "sdk_path", "ndk_path", "sdk_root", "ndk_root", "java_home", "gradle_home",
            "keystore_path", "keystore_password", "key_password", "store_password",
            "signing_secret", "signing_password", "signing_key", "private_key",
            "client_secret", "api_key", "secret", "token", "password", "passphrase", "credentials",
        )
        private val ALLOWED_TOP_KEYS = setOf(
            "app_id", "namespace", "name", "library_name", "version_code", "version_name",
            "min_sdk", "target_sdk", "compile_sdk", "abis", "host", "module_type",
            "native_library", "bindings", "launcher_activity", "enabled_services",
        )
        private val JAVA_KEYWORDS = setOf(
            "abstract", "assert", "boolean", "break", "byte", "case", "catch", "char", "class",
            "const", "continue", "default", "do", "double", "else", "enum", "extends", "final",
            "finally", "float", "for", "goto", "if", "implements", "import", "instanceof", "int",
            "interface", "long", "native", "new", "package", "private", "protected", "public",
            "return", "short", "static", "strictfp", "super", "switch", "synchronized", "this",
            "throw", "throws", "transient", "try", "void", "volatile", "while", "true", "false", "null",
        )

        fun sha256Hex(bytes: ByteArray): String =
            MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }

        fun jsonStr(value: String): String {
            val sb = StringBuilder("\"")
            for (ch in value) {
                when (ch) {
                    '\\' -> sb.append("\\\\")
                    '"' -> sb.append("\\\"")
                    '\n' -> sb.append("\\n")
                    '\r' -> sb.append("\\r")
                    '\t' -> sb.append("\\t")
                    else -> if (ch.code < 0x20) sb.append("\\u%04x".format(ch.code)) else sb.append(ch)
                }
            }
            sb.append('"')
            return sb.toString()
        }

        private fun isForbiddenKey(key: String): Boolean {
            val lower = key.lowercase()
            return lower in FORBIDDEN_KEYS ||
                lower.contains("password") ||
                lower.contains("secret") ||
                lower.contains("private_key")
        }

        private fun isValidReverseDns(value: String): Boolean {
            if (value.isEmpty() || value.length > 150) return false
            val parts = value.split('.')
            if (parts.size < 2) return false
            return parts.all { seg ->
                seg.isNotEmpty() &&
                    seg[0].isLetter() &&
                    seg.all { it.isLetterOrDigit() || it == '_' } &&
                    seg !in JAVA_KEYWORDS
            }
        }

        private fun isRelativeSafePath(path: String): Boolean {
            if (path.isBlank()) return false
            if (path.startsWith('/') || path.startsWith('\\') || path.startsWith("~/") || path.startsWith("~\\")) {
                return false
            }
            if (path.length >= 2 && path[0].isLetter() && path[1] == ':') return false
            return path.split('/', '\\').none { it == ".." }
        }

        private fun deriveLibraryName(name: String): String {
            val cleaned = name.lowercase().replace(Regex("[^a-z0-9]+"), "_").trim('_')
            return if (cleaned.isEmpty() || !cleaned[0].isLetter()) "agni_app" else cleaned
        }

        private fun unquote(raw: String): String {
            val trimmed = raw.trim()
            if (trimmed.length >= 2 && trimmed.startsWith('"') && trimmed.endsWith('"')) {
                return trimmed.substring(1, trimmed.length - 1)
                    .replace("\\\"", "\"")
                    .replace("\\\\", "\\")
            }
            return trimmed
        }

        private fun parseStringArray(raw: String, field: String): List<String> {
            val trimmed = raw.trim()
            if (!trimmed.startsWith('[') || !trimmed.endsWith(']')) {
                throw GradleException("android.toml [$field]: expected array, got '$trimmed'")
            }
            val inner = trimmed.substring(1, trimmed.length - 1).trim()
            if (inner.isEmpty()) return emptyList()
            return inner.split(',').map { elem ->
                val t = elem.trim()
                if (!t.startsWith('"') || !t.endsWith('"')) {
                    throw GradleException("android.toml [$field]: expected quoted string element, got '$t'")
                }
                unquote(t)
            }
        }

        fun parseFile(file: File): AgniAndroidDescriptor {
            if (!file.isFile) {
                throw GradleException("android.toml not found: ${file.absolutePath}")
            }
            val bytes = file.readBytes()
            val text = bytes.toString(Charsets.UTF_8)
            val parsed = parseText(text, sha256Hex(bytes))
            // Single authority check against sibling agni.toml
            val agniToml = File(file.parentFile, "agni.toml")
            if (agniToml.isFile) {
                val hasAndroidSection = agniToml.readLines().any { it.trim() == "[android]" }
                if (hasAndroidSection) {
                    throw GradleException("Single authority violated: android.toml coexists with [android] in agni.toml")
                }
            }
            return parsed
        }

        fun parseText(text: String, sha256: String = sha256Hex(text.toByteArray(Charsets.UTF_8))): AgniAndroidDescriptor {
            val top = linkedMapOf<String, String>()
            val servicesSection = linkedMapOf<String, String>()
            var currentSection = ""

            for ((idx, rawLine) in text.lines().withIndex()) {
                val line = rawLine.substringBefore('#').trim()
                if (line.isEmpty()) continue
                if (line.startsWith('[') && line.endsWith(']')) {
                    currentSection = line.substring(1, line.length - 1).trim()
                    continue
                }
                val eq = line.indexOf('=')
                if (eq <= 0) {
                    throw GradleException("android.toml line ${idx + 1}: invalid assignment '$line'")
                }
                val key = line.substring(0, eq).trim()
                val value = line.substring(eq + 1).trim()
                if (isForbiddenKey(key)) {
                    val fq = if (currentSection.isEmpty()) key else "$currentSection.$key"
                    throw GradleException("android.toml forbidden key '$fq': local SDK paths and signing secrets are forbidden")
                }
                when (currentSection) {
                    "" -> {
                        if (key in top) throw GradleException("android.toml duplicate key '$key'")
                        if (key !in ALLOWED_TOP_KEYS) throw GradleException("android.toml unknown key '$key'")
                        top[key] = value
                    }
                    "services" -> servicesSection[key] = value
                    "template" -> {
                        if (key != "id" && key != "revision") {
                            throw GradleException("android.toml unknown key 'template.$key'")
                        }
                    }
                    else -> throw GradleException("android.toml unknown section '[$currentSection]'")
                }
            }

            fun reqStr(k: String): String =
                unquote(top[k] ?: throw GradleException("android.toml missing required key '$k'"))
            fun reqInt(k: String): Int =
                (top[k] ?: throw GradleException("android.toml missing required key '$k'")).toIntOrNull()
                    ?: throw GradleException("android.toml key '$k' must be an integer")
            fun optInt(k: String): Int? = top[k]?.let {
                it.toIntOrNull() ?: throw GradleException("android.toml key '$k' must be an integer")
            }

            val appId = reqStr("app_id")
            if (!isValidReverseDns(appId)) throw GradleException("android.toml invalid app_id '$appId'")
            val namespace = reqStr("namespace")
            if (!isValidReverseDns(namespace)) throw GradleException("android.toml invalid namespace '$namespace'")
            val name = reqStr("name").trim()
            if (name.isEmpty()) throw GradleException("android.toml name must be non-empty")
            val libraryName = top["library_name"]?.let(::unquote) ?: deriveLibraryName(name)
            if (!libraryName.matches(Regex("[A-Za-z][A-Za-z0-9_]{0,63}"))) {
                throw GradleException("android.toml invalid library_name '$libraryName'")
            }

            val versionCode = reqInt("version_code")
            if (versionCode < 1 || versionCode > 2_100_000_000) {
                throw GradleException("android.toml invalid version_code $versionCode")
            }
            val versionName = reqStr("version_name").trim()
            if (versionName.isEmpty()) throw GradleException("android.toml version_name must be non-empty")

            val minSdk = reqInt("min_sdk")
            if (minSdk < 28 || minSdk > 37) throw GradleException("android.toml min_sdk $minSdk out of range [28, 37]")
            val targetSdk = optInt("target_sdk")
            if (targetSdk != null && targetSdk < minSdk) {
                throw GradleException("android.toml target_sdk $targetSdk < min_sdk $minSdk")
            }
            val compileSdk = optInt("compile_sdk")
            if (compileSdk != null && compileSdk < (targetSdk ?: minSdk)) {
                throw GradleException("android.toml compile_sdk $compileSdk < target_sdk/min_sdk")
            }

            val abis = parseStringArray(top["abis"] ?: throw GradleException("android.toml missing 'abis'"), "abis")
            if (abis.isEmpty()) throw GradleException("android.toml abis must be non-empty")
            val seenAbis = mutableSetOf<String>()
            for (abi in abis) {
                if (abi !in SUPPORTED_ABIS) throw GradleException("android.toml unsupported ABI '$abi'")
                if (!seenAbis.add(abi)) throw GradleException("android.toml duplicate ABI '$abi'")
            }

            val host = reqStr("host")
            if (host != "kotlin" && host != "veyl") {
                throw GradleException("android.toml host must be 'kotlin' or 'veyl', got '$host'")
            }
            val moduleType = top["module_type"]?.let(::unquote) ?: "app"
            if (moduleType !in setOf("app", "library", "hybrid")) {
                throw GradleException("android.toml invalid module_type '$moduleType'")
            }

            val nativeLibrary = reqStr("native_library")
            if (!isRelativeSafePath(nativeLibrary)) {
                throw GradleException("android.toml native_library '$nativeLibrary' must be a safe relative path")
            }
            val bindings = top["bindings"]?.let(::unquote)
            if (bindings != null && !isRelativeSafePath(bindings)) {
                throw GradleException("android.toml bindings '$bindings' must be a safe relative path")
            }
            if (host == "kotlin" && bindings == null) {
                throw GradleException("android.toml requires 'bindings' when host = \"kotlin\"")
            }

            val enabledServices = mutableListOf<String>()
            if (top.containsKey("enabled_services") && servicesSection.isNotEmpty()) {
                throw GradleException("android.toml authority conflict: use either enabled_services or [services]")
            }
            top["enabled_services"]?.let { raw ->
                val seen = mutableSetOf<String>()
                for (svc in parseStringArray(raw, "enabled_services")) {
                    if (svc !in ALLOWED_SERVICES) throw GradleException("android.toml unknown service '$svc'")
                    if (!seen.add(svc)) throw GradleException("android.toml duplicate service '$svc'")
                    enabledServices.add(svc)
                }
            }
            for ((svc, rawVal) in servicesSection) {
                if (svc !in ALLOWED_SERVICES) throw GradleException("android.toml unknown service 'services.$svc'")
                when (rawVal) {
                    "true" -> enabledServices.add(svc)
                    "false" -> {}
                    else -> throw GradleException("android.toml services.$svc must be boolean")
                }
            }

            return AgniAndroidDescriptor(
                appId = appId,
                namespace = namespace,
                name = name,
                libraryName = libraryName,
                versionCode = versionCode,
                versionName = versionName,
                minSdk = minSdk,
                targetSdk = targetSdk,
                compileSdk = compileSdk,
                abis = abis,
                host = host,
                moduleType = moduleType,
                nativeLibrary = nativeLibrary,
                bindings = bindings,
                enabledServices = enabledServices,
                descriptorSha256 = sha256,
            )
        }
    }
}
