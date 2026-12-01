// NOTE: not run in this environment (see android/README.md). Plugin versions
// live in android/build.gradle.kts so the root and the module cannot drift.
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

android {
    namespace = "com.wanyi.agent"
    compileSdk = 34
    ndkVersion = "27.0.12077973"

    defaultConfig {
        applicationId = "com.wanyi.agent"
        minSdk = 26
        targetSdk = 34
        versionCode = 1
        versionName = "0.1.0"
        ndk {
            // Build the native library for the same ABIs the portable core
            // cross-compiles to; add armeabi-v7a once it is verified.
            abiFilters += listOf("arm64-v8a", "x86_64")
        }
        externalNativeBuild {
            cmake {
                // Static C++ runtime: the portable library is C++17 and the
                // APK should not need libc++_shared.so. jni.h comes from the
                // NDK sysroot, so no JDK headers are needed.
                arguments += listOf("-DCMAKE_ANDROID_STL_TYPE=c++_static")
            }
        }
    }

    externalNativeBuild {
        cmake {
            // The portable library is built by android/CMakeLists.txt, not by
            // the app's own CMakeLists: point at the wrapper that adds the JNI
            // layer and the app target. No `version` here on purpose: it would
            // pin AGP to $SDK/cmake/<version>, and the host's CMake 3.28 works
            // fine (find it via PATH, or set cmake.dir in local.properties).
            path = file("CMakeLists.txt")
        }
    }


    buildFeatures {
        compose = true
        buildConfig = true
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }

    packaging {
        // c++_shared is part of the APK; the static wanyi_agent archive is
        // linked into libwanyi_agent.so by CMake.
        jniLibs {
            useLegacyPackaging = false
        }
    }
}

// The on-device recognizer for a map app's spoken guidance: large binaries
// fetched (checksummed) by android/scripts/fetch_speech.sh, not committed.
val fetchSpeech by tasks.registering(Exec::class) {
    val aar = file("libs/sherpa-onnx.aar")
    val model = file("src/main/assets/asr/model.int8.onnx")
    onlyIf { !aar.exists() || !model.exists() }
    commandLine("sh", rootProject.file("scripts/fetch_speech.sh").absolutePath)
}
tasks.named("preBuild") { dependsOn(fetchSpeech) }

dependencies {
    implementation(files("libs/sherpa-onnx.aar"))
    implementation(platform("androidx.compose:compose-bom:2024.09.00"))
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.material3:material3")
    // SF Symbol counterparts (eyeglasses, branch, archive, ...) for parity with iOS.
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.activity:activity-compose:1.9.2")
    implementation("androidx.lifecycle:lifecycle-viewmodel-compose:2.8.6")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.8.1")
    testImplementation("junit:junit:4.13.2")
}
