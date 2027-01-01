plugins {
    `kotlin-dsl`
    `java-gradle-plugin`
    `maven-publish`
}

group = "dev.agni.android"
version = "0.1.0"

java {
    sourceCompatibility = JavaVersion.VERSION_17
    targetCompatibility = JavaVersion.VERSION_17
}

kotlin {
    jvmToolchain(17)
}

dependencies {
    compileOnly("com.android.tools.build:gradle-api:8.7.3")
    testImplementation("junit:junit:4.13.2")
    testImplementation("com.android.tools.build:gradle-api:8.7.3")
}

gradlePlugin {
    plugins {
        create("agniAndroid") {
            id = "dev.agni.android"
            displayName = "Agni Android Gradle Plugin"
            description = "Cacheable, configuration-cache-safe Android build integration for Agni native libraries and Veyl apps."
            implementationClass = "dev.agni.android.AgniAndroidPlugin"
        }
    }
}
