plugins { id("com.android.application") }

android {
    namespace = "dev.netherlink"
    compileSdk = 35
    ndkVersion = "27.3.13750724"

    defaultConfig {
        applicationId = "dev.netherlink"
        // targetSdk 与 dev 版（3.10.100：targetSdk 28）保持一致：游戏进程运行的是 dev 版自己的代码，
        // 随 targetSdk 变化的系统行为（动态广播导出标志、PendingIntent 可变性等）必须与它的预期一致。
        // minSdk 不能高于 targetSdk；宿主实际需要 Android 11（ResourcesLoader），由 LauncherActivity 运行时检查。
        minSdk = 28
        targetSdk = 28
        versionCode = 1
        versionName = "0.1.0"
        ndk { abiFilters += "arm64-v8a" } // dev 版只提供 arm64-v8a

        externalNativeBuild {
            cmake {
                // 只构建 agent 原生库；单元测试与 spike 工具由根工程的 CMake 预设负责
                arguments += listOf(
                    "-DNETHERLINK_BUILD_TESTS=OFF",
                    "-DNETHERLINK_BUILD_SPIKES=OFF",
                    "-DANDROID_STL=c++_static",
                )
                targets += listOf("netherlink_agent", "netherlink_game")
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("../../CMakeLists.txt")
            version = "3.31.6"
        }
    }

    buildFeatures { buildConfig = true }

    // 原生库解压到 nativeLibraryDir：游戏类加载器的库搜索路径按目录查找 libnetherlink_game.so
    packaging { jniLibs { useLegacyPackaging = true } }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    buildTypes {
        release { isMinifyEnabled = false }
    }

    lint {
        disable += "ExpiredTargetSdkVersion"
        // Manifest 里声明的 com.mojang.minecraftpe.MainActivity 由 dev 版在运行时提供。
        disable += "MissingClass"
        checkReleaseBuilds = false
    }
}

dependencies {
    compileOnly(project(":engine-contract"))
}
