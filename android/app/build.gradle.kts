import java.io.FileInputStream
import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

val keystoreProps = Properties()
val rootKeystoreFile = rootProject.file("../keystore.properties")
val androidKeystoreFile = rootProject.file("keystore.properties")
when {
    rootKeystoreFile.exists() -> FileInputStream(rootKeystoreFile).use { keystoreProps.load(it) }
    androidKeystoreFile.exists() -> FileInputStream(androidKeystoreFile).use { keystoreProps.load(it) }
}

val releaseStorePath: String? =
    (project.findProperty("key.store") as String?)?.takeIf { it.isNotBlank() }
        ?: keystoreProps.getProperty("storeFile")?.takeIf { it.isNotBlank() }
val releaseStorePassword: String? =
    (project.findProperty("key.store.password") as String?)?.takeIf { it.isNotBlank() }
        ?: keystoreProps.getProperty("storePassword")?.takeIf { it.isNotBlank() }
val releaseKeyAlias: String? =
    (project.findProperty("key.alias") as String?)?.takeIf { it.isNotBlank() }
        ?: keystoreProps.getProperty("keyAlias")?.takeIf { it.isNotBlank() }
val releaseKeyPassword: String? =
    (project.findProperty("key.alias.password") as String?)?.takeIf { it.isNotBlank() }
        ?: keystoreProps.getProperty("keyPassword")?.takeIf { it.isNotBlank() }

val resolvedKeystoreFile = releaseStorePath?.let { path ->
    val direct = file(path)
    if (direct.exists()) direct else rootProject.file("../$path")
}
val hasReleaseSigning = resolvedKeystoreFile != null &&
    resolvedKeystoreFile.exists() &&
    !releaseStorePassword.isNullOrBlank() &&
    !releaseKeyAlias.isNullOrBlank() &&
    !releaseKeyPassword.isNullOrBlank()

val requestedNdk = (project.findProperty("ndkVersion") as String?)?.takeIf { it.isNotBlank() }
val sdkRootEnv = System.getenv("ANDROID_HOME") ?: System.getenv("ANDROID_SDK_ROOT") ?: ""
val resolvedNdkVersion = when {
    requestedNdk != null -> requestedNdk
    sdkRootEnv.isNotBlank() && file("$sdkRootEnv/ndk/27.2.12479018").exists() -> "27.2.12479018"
    sdkRootEnv.isNotBlank() && file("$sdkRootEnv/ndk/25.1.8937393").exists() -> "25.1.8937393"
    else -> "27.2.12479018"
}

val pythonExecutable = listOf("/usr/bin/python3", "/usr/local/bin/python3", "/usr/bin/python")
    .firstOrNull { file(it).exists() }

android {
    namespace = "com.lvonasek.csvr"
    ndkVersion = resolvedNdkVersion

    defaultConfig {
        applicationId = "com.lvonasek"
        applicationIdSuffix = "csvr"
        versionCode = 108
        versionName = "1.0.7.1"
        minSdk = 26
        targetSdk = 26
        compileSdk = 34

        externalNativeBuild {
            cmake {
                abiFilters("arm64-v8a")
                arguments("-DANDROID_USE_LEGACY_TOOLCHAIN_FILE=OFF")
                if (pythonExecutable != null) {
                    arguments("-DPYTHON_EXECUTABLE=$pythonExecutable")
                }
            }
        }
    }

    externalNativeBuild {
        cmake {
            version = "3.22.1"
            path = file("CMakeLists.txt")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_1_8
        targetCompatibility = JavaVersion.VERSION_1_8
    }

    kotlinOptions {
        jvmTarget = "1.8"
    }

    signingConfigs {
        if (hasReleaseSigning) {
            create("release") {
                storeFile = resolvedKeystoreFile
                storePassword = releaseStorePassword
                keyAlias = releaseKeyAlias
                keyPassword = releaseKeyPassword
            }
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
            isShrinkResources = false
            isDebuggable = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro"
            )
        }

        release {
            isMinifyEnabled = false
            isShrinkResources = false
            signingConfig = if (hasReleaseSigning) {
                signingConfigs.getByName("release")
            } else {
                signingConfigs.getByName("debug")
            }
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro"
            )
        }
    }

    sourceSets {
        getByName("main") {
            assets.srcDirs("../../3rdparty/xash3d-fwgs/3rdparty/extras/xash-extras", "../../3rdparty/cs16client-extras")
            java.srcDir("../../3rdparty/SDL/android-project/app/src/main/java")
            jniLibs.srcDirs("../../3rdparty/xash3d-fwgs/3rdparty/openxr/lib/android")
        }
    }

    lint {
        abortOnError = false
    }

    buildFeatures {
        viewBinding = true
        buildConfig = true
    }

    androidResources {
        noCompress += ""
    }

    packaging {
        jniLibs {
            useLegacyPackaging = true
            keepDebugSymbols.add("**/*.so")
        }
    }
}

dependencies {
    implementation(files("src/main/libs/haptic_service.aar"))
}
