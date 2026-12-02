plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

android {
    namespace = "com.androwin"
    compileSdk = 36

    defaultConfig {
        applicationId = "com.androwin"
        // targetSdk 28 is DELIBERATE (like Termux): Android 10+ (targetSdk 29+)
        // blocks execve() of downloaded binaries from the app's data directory
        // (SELinux W^X). AndroWIN's engine is a downloaded QEMU binary — it can
        // only be executed when the app targets API 28. minSdk follows targetSdk.
        minSdk = 28
        targetSdk = 28

        versionCode = 21
        versionName = "0.3.19"

        ndk {
            // Single host ABI: one package carries all guest targets.
            abiFilters += listOf("arm64-v8a")
        }

        externalNativeBuild {
            cmake {
                cppFlags += listOf("-std=c++20")
                arguments += listOf(
                    "-DANDROID_STL=c++_shared",
                    // 16 KB page-size devices (Android 15+): without this the
                    // native library fails to dlopen and every engine call
                    // crashes. NDK r27 honours this flag; r28+ aligns always.
                    "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON"
                )
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            // Signing is configured from protected environment variables in CI.
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    buildFeatures {
        compose = true
    }

    packaging {
        // Equivalent of android:extractNativeLibs="true" (kept out of the
        // manifest per AGP guidance) — native libs load from the APK directly.
        jniLibs.useLegacyPackaging = true
    }
}

dependencies {
    // Compose BOM pins the whole Compose set (ui, material3, tooling) to a
    // tested-together version. Without it, versionless Compose artifacts
    // cannot resolve.
    val composeBom = platform("androidx.compose:compose-bom:2024.12.01")
    implementation(composeBom)
    debugImplementation(composeBom)

    implementation("androidx.core:core-ktx:1.17.0")
    implementation("androidx.activity:activity-compose:1.11.0")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:2.9.4")
    implementation("androidx.lifecycle:lifecycle-viewmodel-compose:2.9.4")
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.ui:ui-tooling-preview")
    implementation("androidx.navigation:navigation-compose:2.9.0")
    debugImplementation("androidx.compose.ui:ui-tooling")
}
