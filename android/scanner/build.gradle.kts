// 扫码解码器：zxing-core 加一个很薄的包装。不进入主 APK 的 classes.dex，而是编译成单独的 dex 放进 assets
// （见 app/build.gradle.kts 的 scannerDex），只在主进程打开扫码页时加载。
// 原因：dev 版自带 zxing，游戏类加载器优先加载宿主的类，若宿主也带 zxing 会替换掉 dev 版自己的版本。
plugins { `java-library` }

java {
    sourceCompatibility = JavaVersion.VERSION_17
    targetCompatibility = JavaVersion.VERSION_17
}

dependencies {
    implementation("com.google.zxing:core:3.5.3")
}
