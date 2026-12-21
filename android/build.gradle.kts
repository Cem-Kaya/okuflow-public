buildscript {
    dependencies {
        // AGP owns Kotlin integration; upgrade its runtime KGP without kotlin-android.
        classpath(libs.kotlin.gradle.plugin)
    }
}

plugins {
    alias(libs.plugins.android.application) apply false
    alias(libs.plugins.kotlin.compose) apply false
}

// settings.gradle.kts sets every project's build directory (.build/android).
