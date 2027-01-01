plugins {
    id("com.android.application") version "8.7.3"
    id("org.jetbrains.kotlin.android") version "2.0.21"
}

android {
    namespace = "dev.agni.fieldnotes"
    compileSdk = 35

    defaultConfig {
        applicationId = "dev.agni.fieldnotes"
        minSdk = 28
        targetSdk = 35
        versionCode = 1
        versionName = "1.0.0"

        ndk {
            abiFilters += listOf("arm64-v8a", "x86_64")
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = true
            isShrinkResources = true
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
    sourceSets {
        getByName("main").java.srcDirs(
            file("../../../../../agni-packages/packages/veyl/android-host/src/main/kotlin"),
            file("../../../../tools/android/services-host/core/src/main/kotlin"),
            file("../../../../tools/android/services-host/p0-core/src/main/kotlin"),
            file("../../../../tools/android/services-host/p1-essential/src/main/kotlin"),
        )
    }
    packaging {
        jniLibs {
            useLegacyPackaging = false
        }
    }
}

dependencies {
    implementation("androidx.activity:activity-ktx:1.9.3")
    implementation("androidx.lifecycle:lifecycle-viewmodel-ktx:2.8.7")
}
