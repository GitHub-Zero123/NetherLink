// 只参与编译的 dev 版类声明（compileOnly），不会打包进 APK；实现来自手机上已安装的 dev 版。
plugins { id("com.android.library") }

android {
    namespace = "dev.netherlink.contract"
    compileSdk = 35
    defaultConfig { minSdk = 30 }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
