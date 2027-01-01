pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}

rootProject.name = "agni-android-services-host"

// Strictly modular opt-in inclusion: empty sample includes ONLY :core.
// Enable individual services via Gradle properties: -Pagni.services=p0-core,p1-essential
include(":core")

val enabledProp = providers.gradleProperty("agni.services").orNull ?: ""
val enabledServices = enabledProp
    .split(",")
    .map { it.trim() }
    .filter { it.isNotEmpty() }
    .toSet()

val allowedModules = setOf(
    "p0-core",
    "p1-essential",
    "p2-camera-picker",
    "p2-location",
    "p2-biometrics",
    "p2-sensors",
    "p3-workmanager",
    "p3-appwidget",
    "p4-billing",
    "p4-media",
)

for (svc in enabledServices) {
    require(svc in allowedModules) { "Unknown agni service module: $svc" }
    include(":$svc")
}
