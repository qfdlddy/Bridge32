// ZettaBridge launcher. Generated native/runtime inputs come only from build/launcher.
// Plain Java, UI built in code, no AndroidX.
import java.io.File
import java.util.Properties

plugins {
    id("com.android.application")
}

// The release key lives outside the repository: ~/.zettabridge/signing.properties names the
// keystore and its passwords. Without that file the release build stays unsigned, so a clone
// without the key still builds.
val signingProps = Properties()
val signingPropsFile = File(System.getProperty("user.home"), ".zettabridge/signing.properties")
if (signingPropsFile.isFile) {
    signingPropsFile.inputStream().use { stream -> signingProps.load(stream) }
}
val releaseKeystore: File? = signingProps.getProperty("storeFile")?.let { path -> File(path) }
val hasReleaseKey = releaseKeystore != null && releaseKeystore.isFile

android {
    namespace = "com.zettabridge.launcher"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.bridge32.launcher"
        minSdk = 26
        targetSdk = 35
        versionCode = 2
        versionName = "0.1.1"
        ndk { abiFilters += "arm64-v8a" }
    }

    buildFeatures {
        buildConfig = true
    }

    flavorDimensions += "mode"
    productFlavors {
        create("launcher") {
            dimension = "mode"
            buildConfigField("boolean", "STANDALONE_MODE", "false")
        }
    }

    androidResources {
        noCompress += listOf("apk", "obb", "so")
    }

    signingConfigs {
        if (hasReleaseKey) {
            create("release") {
                storeFile = releaseKeystore
                storePassword = signingProps.getProperty("storePassword")
                keyAlias = signingProps.getProperty("keyAlias")
                keyPassword = signingProps.getProperty("keyPassword")
                enableV1Signing = false
                enableV2Signing = true
                enableV3Signing = true
            }
        }
    }
    buildTypes {
        debug {
            // Every diagnostic stays compiled in and reachable: this is the bring-up build.
            buildConfigField("boolean", "DISABLE_DIAGNOSTICS", "false")
        }
        release {
            isDebuggable = false
            isMinifyEnabled = false
            // The shipped build drops the launcher-side diagnostics; the core is built with
            // ZB_DISABLE_TELEMETRY (gl census, frame probe, watchdog sampling, logging) by
            // tools/build_release_core.sh, whose output is the bundle this type consumes.
            buildConfigField("boolean", "DISABLE_DIAGNOSTICS", "true")
            signingConfig = if (hasReleaseKey) signingConfigs.getByName("release") else null
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    sourceSets {
        // Each build type consumes its own bundle so the native core matches the Java flags:
        // build/launcher is the diagnostic tree (tools/make_launcher_bundle.sh) and
        // build/launcher-release is the telemetry-free tree (tools/build_release_core.sh).
        getByName("debug") {
            assets.srcDir(rootProject.file("../../build/launcher/assets"))
            jniLibs.srcDir(rootProject.file("../../build/launcher/jniLibs"))
        }
        getByName("release") {
            assets.srcDir(rootProject.file("../../build/launcher-release/assets"))
            jniLibs.srcDir(rootProject.file("../../build/launcher-release/jniLibs"))
        }
    }
}

dependencies {
    // Apache-2.0. Lifts hidden API restrictions for the framework hooks in the :guest process.
    implementation("org.lsposed.hiddenapibypass:hiddenapibypass:6.1")
    // Apache-2.0. Pure-Java v1/v2/v3 APK signer for on-device standalone APK export.
    implementation("com.android.tools.build:apksig:8.7.3")
}
