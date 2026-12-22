import java.util.Properties

plugins { id("com.android.application") }

android {
    namespace = "dev.netherlink"
    compileSdk = 35
    ndkVersion = "27.3.13750724"

    defaultConfig {
        applicationId = "dev.netherlink"
        if (providers.gradleProperty("nlkTestApp").isPresent) {
            applicationId = "dev.netherlink.test"
            testInstrumentationRunner = "dev.netherlink.testtools.RouteSmoke"
        }
        // 默认 debug 的测试 APK 不能占用真机测试版的包名。
        testApplicationId = "dev.netherlink.routesmoke"
        // targetSdk 与 dev 版（3.10.100：targetSdk 28）保持一致：游戏进程运行的是 dev 版自己的代码，
        // 随 targetSdk 变化的系统行为（动态广播导出标志、PendingIntent 可变性等）必须与它的预期一致。
        // minSdk 不能高于 targetSdk；宿主实际需要 Android 11（ResourcesLoader），由 LauncherActivity 运行时检查。
        minSdk = 28
        targetSdk = 28
        versionCode = 3
        versionName = "0.1.2"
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

    buildFeatures {
        buildConfig = true
        aidl = true
    }

    // 原生库解压到 nativeLibraryDir：游戏类加载器的库搜索路径按目录查找 libnetherlink_game.so
    packaging { jniLibs { useLegacyPackaging = true } }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    // 发布签名：密钥由维护者自己生成并保管，不进仓库。从 android/keystore.properties（已在 .gitignore 中）
    // 或环境变量读取：storeFile / storePassword / keyAlias / keyPassword，
    // 对应 NETHERLINK_KEYSTORE / NETHERLINK_KEYSTORE_PASSWORD / NETHERLINK_KEY_ALIAS / NETHERLINK_KEY_PASSWORD。
    // 没有配置时 release 用调试密钥签名，只能用来测试；tools/release/package.py 会拒绝打包这样的 APK。
    val releaseKeys = Properties().apply {
        val file = rootProject.file("keystore.properties")
        if (file.isFile) file.inputStream().use { load(it) }
    }
    fun releaseKey(name: String, env: String): String? = releaseKeys.getProperty(name) ?: System.getenv(env)
    val releaseStore = releaseKey("storeFile", "NETHERLINK_KEYSTORE")

    signingConfigs {
        if (releaseStore != null) {
            create("release") {
                storeFile = rootProject.file(releaseStore)
                storePassword = releaseKey("storePassword", "NETHERLINK_KEYSTORE_PASSWORD")
                keyAlias = releaseKey("keyAlias", "NETHERLINK_KEY_ALIAS")
                keyPassword = releaseKey("keyPassword", "NETHERLINK_KEY_PASSWORD")
                enableV1Signing = false // minSdk 28：v2/v3 签名即可
                enableV2Signing = true
                enableV3Signing = true
            }
        }
    }

    buildTypes {
        release {
            // R8：删除未用代码与资源、优化，不混淆类名（原因见 proguard-rules.pro）
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
            signingConfig = if (releaseStore != null) signingConfigs.getByName("release") else {
                logger.warn("NetherLink: no release keystore configured; release is signed with the debug key (testing only)")
                signingConfigs.getByName("debug")
            }
        }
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

// ---- 扫码解码器：单独编译成 assets/scanner/classes.dex（说明见 scanner/build.gradle.kts） ----
val scannerAssets = layout.buildDirectory.dir("generated/scanner/assets")
val scannerDex = tasks.register<JavaExec>("scannerDex") {
    val scanner = project(":scanner")
    val jar = scanner.tasks.named<Jar>("jar")
    val runtime = scanner.configurations.named("runtimeClasspath")
    val rules = scanner.file("proguard-rules.pro")
    val platform = android.sdkDirectory.resolve("platforms/android-${android.compileSdk}/android.jar")
    dependsOn(jar)
    inputs.files(jar.flatMap { it.archiveFile }, runtime, rules, platform)
    outputs.dir(scannerAssets)
    val output = scannerAssets.get().dir("scanner").asFile
    // 主 APK 的 R8 看不到 assets 内的独立 dex，因此在打包前单独裁剪它。
    classpath(android.sdkDirectory.resolve("build-tools/${android.buildToolsVersion}/lib/d8.jar"))
    mainClass.set("com.android.tools.r8.R8")
    doFirst {
        output.deleteRecursively()
        output.mkdirs()
        args("--release", "--min-api", "28", "--no-data-resources", "--lib", platform,
                "--pg-conf", rules, "--output", output, jar.get().archiveFile.get().asFile)
        args(runtime.get().files)
    }
}
android.sourceSets.getByName("main").assets.srcDir(scannerAssets)
tasks.configureEach {
    if (name.startsWith("merge") && name.endsWith("Assets")) {
        dependsOn(scannerDex)
    }
}
