pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}

dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        // Consume pre-published Agni AAR from local Maven repo with ZERO Agni installation.
        mavenLocal()
        google()
        mavenCentral()
    }
}

rootProject.name = "aar-consumer"
include(":app")
