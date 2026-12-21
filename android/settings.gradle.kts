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
        google()
        mavenCentral()
    }
}

rootProject.name = "OkuFlowCamera"
include(":app")

// Every project builds into <repository>/.build/android/<project>, beside the
// other ignored build folders; OKUFLOW_ANDROID_BUILD_DIR (absolute) moves it.
// Also applies during IDE sync.
val buildRootOverride = providers.environmentVariable("OKUFLOW_ANDROID_BUILD_DIR").orNull
require(buildRootOverride.isNullOrEmpty() || java.io.File(buildRootOverride).isAbsolute) {
    "OKUFLOW_ANDROID_BUILD_DIR must be an absolute path."
}
val buildRoot = (buildRootOverride?.takeIf { it.isNotEmpty() }?.let { java.io.File(it) }
    ?: java.io.File(rootDir.parentFile, ".build/android")).canonicalFile
gradle.beforeProject {
    layout.buildDirectory.set(java.io.File(buildRoot, name))
    extensions.extraProperties["kotlin.project.persistent.dir"] =
        java.io.File(buildRoot, "kotlin-persistent").absolutePath
}
