// NOTE: not run in this environment (see android/README.md).
plugins {
    id("com.android.application") version "8.5.2" apply false
    id("org.jetbrains.kotlin.android") version "2.0.20" apply false
    // Kotlin 2.0 moved the Compose compiler out of kotlinCompilerExtensionVersion
    // into its own plugin; without it, enabling Compose fails to configure.
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.20" apply false
}
