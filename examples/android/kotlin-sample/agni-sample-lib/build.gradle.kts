plugins {
    id("com.android.library")
    id("org.jetbrains.kotlin.android")
    id("dev.agni.android")
    id("maven-publish")
}

group = "dev.agni.sample"
version = "1.0.0"

android {
    namespace = "dev.agni.sample.lib"
    compileSdk = 35

    defaultConfig {
        minSdk = 28
        consumerProguardFiles("consumer-rules.pro")
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    publishing {
        singleVariant("release") {
            withSourcesJar()
        }
    }
}

agniAndroid {
    descriptor.set(rootProject.layout.projectDirectory.file("android.toml"))
    bindgenScript.set(rootProject.layout.projectDirectory.file("../../../tools/android/bindgen/agni_bindgen.py"))
    jniBridgeSource.set(rootProject.layout.projectDirectory.file("../../../runtime/jni/agni_jni_bridge.c"))
    prebuiltHeader.set(rootProject.layout.projectDirectory.file("include/kotlin_sample.h"))
    runtimePackRoot.set(providers.environmentVariable("AGNI_ANDROID_RUNTIME_PACK").orElse(""))
}

afterEvaluate {
    publishing {
        publications {
            create<MavenPublication>("release") {
                from(components["release"])
                groupId = "dev.agni.sample"
                artifactId = "agni-sample-lib"
                version = "1.0.0"
            }
        }
    }
}
