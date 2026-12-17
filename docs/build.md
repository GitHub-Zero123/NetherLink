# 从源码构建 NetherLink

[返回首页](../README.md) · [验证记录](spike-results.md)

要跟着首页完成第一次调试，需要 **Windows 命令行工具 `nlk.exe`** 和 **Android APK**。构建过程不需要游戏 APK；在安卓设备上启动游戏时才需要已适配的《我的世界测试版》。

## 准备源码

在仓库根目录初始化依赖：

```powershell
git submodule update --init --recursive
```

## Windows 命令行工具

安装 Visual Studio 2022 或更新版本的 C++ 桌面开发工具、CMake 3.24+ 和 Ninja。在已加载 MSVC x64 环境的终端（例如 **x64 Native Tools Command Prompt**）中，从仓库根目录执行：

```powershell
cmake --preset x64-msvc-debug
cmake --build --preset x64-msvc-debug --target nlk
```

产物：`build\x64-msvc-debug\src\host\cli\nlk.exe`。在仓库根目录打开 PowerShell，执行以下命令即可在当前终端使用首页的 `nlk` 示例：

```powershell
$env:Path = "$(Resolve-Path .\build\x64-msvc-debug\src\host\cli);$env:Path"
nlk version
```

如果希望在其他终端或 AI 工具中使用 `nlk`，将 `nlk.exe` 所在目录加入用户的 `PATH`，再重新打开终端或工具。

## Android APK

安装 JDK 17、Android SDK Platform 35，以及 SDK Manager 中的 NDK `27.3.13750724` 和 CMake `3.31.6`。用 `ANDROID_HOME` 或 `android/local.properties` 的 `sdk.dir` 指定 SDK 位置。仓库自带 Gradle Wrapper，无需单独安装 Gradle。

从仓库根目录执行：

```powershell
cd android
.\gradlew.bat assembleDebug
cd ..
```

将 `android\app\build\outputs\apk\debug\app-debug.apk` 安装到已有游戏开发版的安卓设备，然后按[快速上手](../README.md#快速上手)连接电脑。

## 精简发布包

在已加载 MSVC x64、配置好 Android SDK 和 JDK 17 的 PowerShell 中执行：

```powershell
python tools/release/package.py --output-dir dist/optimized
```

省略 `--output-dir` 时输出到 `dist`。发布密钥在本机的 `android/keystore.properties` 或环境变量中配置，不能进入仓库或压缩包。打包脚本只构建 `nlk` 和 `:app:assembleRelease`，按清单收录程序、APK、文档、选关示例和许可证，不递归收录输出目录。

- Windows 的 `x64-msvc-release` 预设对 C++ 使用 `/O1 /Ob1 /Gw`，保留静态 CRT。zstd 的 C 代码仍使用 `/O2`。PC 只链接 fast/dfast 压缩端，Android 只链接解压端；调整同步压缩等级或升级 zstd 时需复核策略表。
- 扫码 dex 由 R8 独立裁剪，只保留二维码解码路径。修改时应验证实际发布 dex，而非只测试未裁剪的 Java 类。用 JDK 17 将 `tests/ScannerDexSmoke.java` 编译到空目录并用 Android Build Tools 的 D8 转为 `smoke.jar`。从 APK 提取 `assets/scanner/classes.dex` 为 `scanner.dex`，将两者放到测试模拟器的 `/data/local/tmp/nlqr/` 并设为只读，运行：

```powershell
adb -s <模拟器序列号> shell 'CLASSPATH=/data/local/tmp/nlqr/smoke.jar app_process /system/bin ScannerDexSmoke /data/local/tmp/nlqr/scanner.dex'
```

## 开发与测试

### Windows 全量构建与单元测试

```powershell
cmake --preset x64-msvc-debug
cmake --build --preset x64-msvc-debug
ctest --preset x64-msvc-debug
.\build\x64-msvc-debug\src\host\cli\nlk.exe schema --json
```

`nlk` 的命令表同时包含已实现和规划中的命令。只有 `available: true` 的命令可以使用。代码执行示例见[首页](../README.md#第一次调试)，链路验证工具见 [tools/spike](../tools/spike/README.md)。

### 单独构建 Android 原生目标

仅调试 C++ 原生库和验证工具时才需要这一步。将 `ANDROID_NDK_HOME` 指向 NDK 目录，然后执行：

```powershell
cmake --preset android-arm64-release
cmake --build --preset android-arm64-release
```

这个预设不会生成 APK。要安装 Android 应用，请使用上面的 Gradle 构建。
