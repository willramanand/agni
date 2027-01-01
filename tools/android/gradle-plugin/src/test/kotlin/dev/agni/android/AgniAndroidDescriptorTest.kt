package dev.agni.android

import org.gradle.api.GradleException
import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class AgniAndroidDescriptorTest {
    private val validToml = """
        app_id = "dev.agni.sample"
        namespace = "dev.agni.sample"
        name = "AgniSample"
        version_code = 1
        version_name = "1.0.0"
        min_sdk = 28
        target_sdk = 35
        compile_sdk = 35
        abis = ["arm64-v8a", "x86_64"]
        host = "kotlin"
        module_type = "app"
        native_library = "src/lib.agni"
        bindings = "bindings.json"
        enabled_services = ["p0.lifecycle", "p0.storage"]
    """.trimIndent()

    @Test
    fun parsesValidDescriptor() {
        val desc = AgniAndroidDescriptor.parseText(validToml)
        assertEquals("dev.agni.sample", desc.appId)
        assertEquals(listOf("arm64-v8a", "x86_64"), desc.abis)
        assertEquals("kotlin", desc.host)
        assertEquals("agnisample", desc.libraryName)
        assertEquals(listOf("p0.lifecycle", "p0.storage"), desc.enabledServices)
    }

    @Test
    fun rejectsForbiddenSdkPathAndSecrets() {
        val withSdk = validToml + "\nsdk_dir = \"/opt/android\"\n"
        assertThrows(GradleException::class.java) { AgniAndroidDescriptor.parseText(withSdk) }

        val withSecret = validToml + "\nkeystore_password = \"hunter2\"\n"
        assertThrows(GradleException::class.java) { AgniAndroidDescriptor.parseText(withSecret) }
    }

    @Test
    fun rejectsDuplicateAbiAndLowMinSdk() {
        val dup = validToml.replace("[\"arm64-v8a\", \"x86_64\"]", "[\"arm64-v8a\", \"arm64-v8a\"]")
        assertThrows(GradleException::class.java) { AgniAndroidDescriptor.parseText(dup) }

        val lowSdk = validToml.replace("min_sdk = 28", "min_sdk = 24")
        assertThrows(GradleException::class.java) { AgniAndroidDescriptor.parseText(lowSdk) }
    }

    @Test
    fun rejectsParentTraversalAndAbsoluteNativePaths() {
        val traversal = validToml.replace("src/lib.agni", "../outside/lib.agni")
        assertThrows(GradleException::class.java) { AgniAndroidDescriptor.parseText(traversal) }

        val winAbs = validToml.replace("src/lib.agni", "C:/repos/lib.agni")
        val ex = assertThrows(GradleException::class.java) { AgniAndroidDescriptor.parseText(winAbs) }
        assertTrue(ex.message!!.contains("relative"))
    }
}
