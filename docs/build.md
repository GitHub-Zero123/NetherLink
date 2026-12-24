# 从源码构建 NetherLink

[返回首页](../README.md) · [验证记录](spike-results.md)

要完成第一次调试，需要 **Windows 的 `nlk.exe` 或 macOS 的 `nlk`** 和 **Android APK**。构建过程不需要游戏 APK；在安卓设备上启动游戏时才需要已适配的《我的世界测试版》。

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

## Windows 桌面工作台（预览版）

工作台和 CLI 由同一个预设构建。使用上面的 MSVC x64 环境。RmlUi 6.3、FreeType 2.14.1 和 SDL 3.2 是 `third_party/` 下的子模块，先执行一次上面的 `git submodule update --init --recursive`。不需要单独安装 Vulkan SDK；运行需要支持 Vulkan 的显卡驱动。

~~~powershell
chcp 65001
cmake --preset x64-msvc-release
cmake --build --preset x64-msvc-release --parallel 8
ctest --preset x64-msvc-release
cmake --install build/x64-msvc-release --component desktop --prefix dist/nlk-gui-win64
& .\dist\nlk-gui-win64\nlk-gui.exe
~~~

请在配置和编译时使用相同的控制台编码，以便 Ninja 正确跟踪 MSVC 的头文件依赖。只构建工作台和配套 CLI 时加 `--target nlk_gui`，只要 CLI 时加 `--target nlk`（都不会构建测试）。调试预设为 `x64-msvc-debug`。两个程序请放在同一目录，使用同一用户的 `NLK_HOME`。

可在构建目录运行 `src\host\cli\nlk-gui.exe --smoke` 验证 Win32 窗口边界、标题栏命中、Vulkan 渲染、十万行虚拟列表、菜单、切页、搜索、键盘导航和空闲停帧。用例还会检查主题切换没有重建交换链，以及系统缩放消息循环中的连续尺寸变化能否提交画面。使用隐藏窗口与合成数据，不读写个人配置或连接设备，结果写入当前目录的 `gui-smoke.log`。普通 CTest 不要求 GPU。

图标图集和多尺寸程序图标已随源码提供，普通构建无需生成。改动图标时，在装有 Edge 或 Chrome 的环境执行 `python tools/dev/gui_icons.py`（加 `--ico` 同时重做程序图标），同步检查 `desktop.rml` 中的图集坐标。

## macOS 桌面工作台（未在真机验证）

窗口层是 SDL3 加 OpenGL，界面、逻辑与 Windows 版共用。需要下面命令行工具所列的环境和子模块。

~~~sh
cmake --preset macos-release
cmake --build --preset macos-release --parallel 8
ctest --preset macos-release
open "$(find build/macos-release -name NetherLink.app -type d | head -1)"
~~~

没有 Mac 时，可以在 Windows 上构建 `x64-msvc-sdl-release` 预设预览 Mac 布局：左上角为系统红黄绿按钮留白，不画自己的最小化、最大化和关闭按钮，快捷键显示为 ⌘。`nlk-gui.exe --smoke <目录>` 会把各页面存成截图。日常在 Windows 上使用请构建 `x64-msvc-release`。

## macOS 命令行工具（测试版）

需要 Xcode 命令行工具、CMake 3.24+、Ninja 和 Python 3。目标系统 macOS 14+，按原生架构编译，无需 Android SDK 或 JDK。预设会连桌面工作台一起构建；只要命令行时给 `cmake --build` 加 `--target nlk`（跳过 `ctest`）。

```sh
cmake --preset macos-release
cmake --build --preset macos-release --parallel 3
ctest --preset macos-release --output-on-failure
./build/macos-release/src/host/cli/nlk version --json
python3 tools/release/package.py --skip-build
```

在 Mac 上也可直接运行 `python3 tools/release/package.py` 构建并组装本机架构的 CLI 包。已有单架构 Mach-O 时可在打包机上用 `--macos-binary <路径>`，架构按文件头识别。输出为 `dist/macos-<架构>/` 下的 ZIP 和 SHA256SUMS.txt，不含 Windows 程序或 APK。使用方法见 [Mac 使用说明](macos.md)。

没有 Mac 时，工作流文件进入仓库默认分支后，从 GitHub Actions → **macOS CLI** → **Run workflow** 手动启动。两个任务分别在 Apple Silicon 和 Intel 上构建、跑 CTest，并校验解压后的 CLI 和后台服务。测试只访问回环地址，USB 测试使用模拟 adb，不会连接个人设备。工作流只上传测试产物，不会创建 Release。测试用临时签名不是 Developer ID 签名或 Apple 公证，正式外部分发前需要单独处理。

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

省略 `--output-dir` 时输出到 `dist`。发布密钥在本机的 `android/keystore.properties` 或环境变量中配置，不能进入仓库或压缩包。Windows 上打包脚本只构建 `nlk`、`nlk_gui` 和 `:app:assembleRelease`（需要上面的子模块），按清单收录命令行、桌面工作台、APK、文档、选关示例和许可证，不递归收录输出目录。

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
