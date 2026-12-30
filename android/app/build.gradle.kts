import java.util.Properties

plugins {
    id("com.android.application")
}

val repositoryRoot = rootDir.parentFile
val rootCMakeLists = repositoryRoot.resolve("CMakeLists.txt")
val versionPropertiesFile = repositoryRoot.resolve("version.properties")
val versionProperties = Properties().apply {
    versionPropertiesFile.reader(Charsets.UTF_8).use(::load)
}
// "0.7.0" for a release, "0.7.0-dev.57+b5b82aa5f" for a test build; the native code computes the same value.
val cmakeVersion = "4.1.2"
val projectVersion = providers.exec {
    val cmake = androidComponents.sdkComponents.sdkDirectory.get().file("cmake/$cmakeVersion/bin/cmake").asFile
    commandLine(cmake.path, "-DROOT=$repositoryRoot", "-P", repositoryRoot.resolve("cmake/BuildVersion.cmake").path)
}.standardOutput.asText.get().trim()
val projectVersionCode = versionProperties.getProperty("versionCode").toInt()
val ogplayCpu = providers.gradleProperty("ogplayCpu").orElse("dynarmic").get()
require(ogplayCpu in setOf("dynarmic", "jit")) { "ogplayCpu must be dynarmic or jit" }

val stagedAssets = layout.buildDirectory.dir("generated/ogplay-assets").get().asFile
val releaseSigningPropertiesFile = rootProject.projectDir.resolve("keystore/release-signing.properties")
val releaseSigningProperties = Properties().apply {
    if (releaseSigningPropertiesFile.isFile) {
        releaseSigningPropertiesFile.inputStream().use(::load)
    }
}

android {
    namespace = "org.poping520.ogplay"
    compileSdk = 36
    ndkVersion = "30.0.16248370"

    defaultConfig {
        applicationId = "org.poping520.ogplay"
        minSdk = 29
        targetSdk = 36
        versionCode = projectVersionCode
        versionName = projectVersion
        ndk {
            abiFilters += "arm64-v8a"
        }
        externalNativeBuild {
            cmake {
                // ogplay_core's C++ API crosses shared libraries, so the STL must be shared too.
                arguments += listOf(
                    "-DANDROID_STL=c++_shared",
                    "-DOGPLAY_BUILD_TESTS=OFF",
                    "-DOGPLAY_RUNTIME_DATA_DIR=$stagedAssets/data",
                )
                if (ogplayCpu == "jit") {
                    arguments += listOf("-DOGPLAY_USE_FASTARM=ON", "-DOGPLAY_FASTARM_JIT=ON")
                }
                targets += listOf("ogplay_android", "ogplay_launcher", "ogplay_stage_data")
            }
        }
    }

    if (releaseSigningPropertiesFile.isFile) {
        signingConfigs {
            create("localRelease") {
                storeFile = rootProject.projectDir.resolve(releaseSigningProperties.getProperty("storeFile"))
                storePassword = releaseSigningProperties.getProperty("storePassword")
                keyAlias = releaseSigningProperties.getProperty("keyAlias")
                keyPassword = releaseSigningProperties.getProperty("keyPassword")
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = rootCMakeLists
            version = cmakeVersion
        }
    }

    buildTypes {
        release {
            if (releaseSigningPropertiesFile.isFile) {
                signingConfig = signingConfigs.getByName("localRelease")
            }
        }
        debug {
            externalNativeBuild {
                cmake {
                    // An unoptimized DexVM is too slow to judge a game on a device.
                    arguments += listOf("-DCMAKE_BUILD_TYPE=RelWithDebInfo", "-DOGPLAY_ANDROID_WEBVIEW_SELFTEST=ON")
                }
            }
        }
    }

    sourceSets.getByName("main") {
        java.directories += repositoryRoot.resolve("third_party/SDL/android-project/app/src/main/java").path
        assets.directories += stagedAssets.path
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

androidComponents {
    onVariants(selector().withBuildType("release")) { variant ->
        variant.outputs.forEach { output ->
            output.outputFileName.set(output.versionName.map { "OGPlay-v$it-android-arm64.apk" })
        }
    }
}

// CMake stages the runtime data, so assets are merged only after the native build.
tasks.configureEach {
    Regex("merge(Debug|Release)Assets").matchEntire(name)?.let { match ->
        dependsOn("externalNativeBuild${match.groupValues[1]}")
    }
}

// Only the public WebView support library; do not pull in other AndroidX components.
dependencies {
    implementation("androidx.webkit:webkit:1.10.0") { isTransitive = false }
}
