# Win64 上直接跑 ARM64 APK 原生代码

独立实验，不接入发布包或 `nlk`。**真实引擎已能在 Windows 上通过 ANGLE 提交清屏帧，尚未显示游戏内容**。
只传入可信的本地 APK。宿主不转发 Android 系统调用，不启动 AVD、ADB、JVM 或 ART，
不修改源 APK，不向其他进程注入代码。它不是针对恶意 APK 的安全沙箱。

## 复现（在仓库根目录执行）

Windows x64，实测 Python 3.13 x64。基础运行环境需要三个 Python 包；使用下面的隔离目录，不写全局 Python 环境。

```powershell
$work = New-Item -ItemType Directory -Force .tmp/apk-host
$env:TEMP = $env:TMP = $work.FullName
$env:PYTHONPATH = Join-Path $work.FullName 'deps'
$env:PYTHONDONTWRITEBYTECODE = '1'
$src = 'tools/spike/apk_host'
python -m pip install --disable-pip-version-check --no-cache-dir --target $env:PYTHONPATH -r "$src/requirements.txt"
```

### 从零构建一个无 DEX 的 APK，验证 ARM64 软件绘制

仅构建样本时需要 `ANDROID_NDK_HOME`（实测 r27）和 `ANDROID_HOME`（平台 35、Build Tools 35.0.1）。
`fixture/build.ps1` 用 NDK Clang 和 aapt2 生成未签名的测试 APK，供本工具读取，不需要安装。

```powershell
pwsh -NoProfile -File "$src/fixture/build.ps1"
$env:NL_SMOKE_APK = "$work/fixture/smoke.apk"
python "$src/native.py" $env:NL_SMOKE_APK "$work/frame-$(Get-Date -Format yyyyMMdd-HHmmss).png"
```

[smoke.c](fixture/smoke.c) 由 ARM64 客端逐像素绘制测试图。宿主调用
`ANativeActivity_onCreate`，派发 start、resume、窗口和退出回调，接收
`ANativeWindow_unlockAndPost` 提交的 RGBA8888 像素并写 PNG（不覆盖已有文件）。
可用 `--lib libfoo.so` 指定另一个有同类入口的库。只支持同步的软件绘制，不解析 Manifest 选择入口，
没有输入队列、通用 Looper 或 EGL。这里的 320×180 测试图**不是**游戏画面。

### 已有的两个 APK

```powershell
$env:NL_AGENT_APK = 'android/app/build/outputs/apk/release/app-release.apk'
$env:NL_ENGINE_APK = 'local/apk/dev_launcher_3.10.100.301421.apk'
python "$src/run.py" agent $env:NL_AGENT_APK
python "$src/run.py" engine $env:NL_ENGINE_APK --activity
python "$src/run.py" engine $env:NL_ENGINE_APK --probe > "$work/report.json"
$LASTEXITCODE   # 当前样本预期为 2：工作线程遇到尚未实现的调用
Get-Content -Raw "$work/report.json" | ConvertFrom-Json | Format-List blocked,lr,lifecycle,asset_opens,distinct_calls
python "$src/test_host.py" -v
```

不带选项的 `engine` 只运行构造、主库 `JNI_OnLoad` 和版本查询；`--activity` 还会等到
GameActivity 工作线程就绪后返回。`--probe` 运行引擎工作线程、事件循环与启动回调。不指定
图形后端时，当前开发版在首次调用 `eglGetDisplay` 时停下，不会用假句柄继续跑。

### 启用真实的 EGL / GLES 离屏渲染

`--angle` 隐含 `--probe`，参数是**可信的 x64 ANGLE DLL 目录**。这里复用 SDK 中现有的
`libEGL.dll`、`libGLESv2.dll` 及其依赖，不启动 emulator，不加载系统镜像，也不分发 DLL。
Windows 动态库在宿主进程中运行，不要将参数指向 APK 解包目录。

```powershell
$env:NL_ANGLE = Join-Path $env:ANDROID_HOME 'emulator/lib64/gles_angle'
$frame = Join-Path $work "engine-$(Get-Date -Format yyyyMMdd-HHmmss).png"
# 有界冒烟：到达两次客端 MainActivity.tick 后退出，成功返回 0。
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --ticks 2 --frame $frame > "$work/smoke.json"
$LASTEXITCODE
# 继续到第一个未支持的接口（退出码 2）或 40 次外层空轮询。
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE > "$work/engine.json"
$r = Get-Content -Raw "$work/engine.json" | ConvertFrom-Json
$r | Format-List blocked,paused,ticks,asset_opens,lifecycle
$r.graphics
python "$src/test_host.py" -v
```

`--ticks` 取 1–32，计数的是收到的 Java 回调，不是世界 tick、FPS 或换帧数。
`--frame` 在有成功的交换时将最后一次交换前读回的 RGBA 缓冲写为 PNG，不覆盖已有文件。
`graphics.uniform` 为真表示所有像素都一样。`blocked` 记录未支持的接口或执行错误，
`paused` 表示正常停在探测预算或指定 tick 目标。`logs` 中部分日志保留原始格式串。
测试中的 APK 和 ANGLE 用例只在显式设置对应环境变量后运行。

## 实测与结论

- NetherLink 0.1.2：26 个构造函数、JNI 1.6，原生返回版本、`arm64-v8a` 和未启动的 agent 状态。没有启动联网服务。
- 开发版 3.10.100.301421：APK 内只有 ARM64 库。递归装入主库和 8 个包内依赖，执行
  1,002,794 条重定位和 1,519 个构造函数。主库 JNI 1.4，两个版本方法返回
  `1.21.130` / `3.10.100.301421`。GameActivity 动态注册 24 个方法，创建工作线程并完成就绪握手。
- 无图形后端也能从 APK 读取 `assets/assets/bootstrap.json` 并进入 `android_main`。
  实际调用动态注册的 start、resume、surface created/changed、focus 五个方法。
  通过客端管道收到了 `0b 0c 01 03 07`，不是仅在宿主记录五次调用。
- 本机 Intel Arc B390 + ANGLE D3D11：EGL 1.5、OpenGL ES 3.0、1280×720 pbuffer。
  引擎发出 `The graphics context was gained`、`MinecraftGame::init && MinecraftGame::setSize!`，
  两次交换均为深灰清屏（最后一帧 RGBA 30/30/31/255），没有菜单或世界画面。
- 本次不设 tick 目标的冷启动创建了 19 个客端线程（含主线程），收到 14 次 `tick()`。
  查询 296 个不同的方法 ID，尝试调用 60 种方法。当前停在
  `MainActivity.calculateAvailableDiskFreeSpace(String)`，参数为 `/data/files/games/com.netease`。
  没有可写应用盘，不能用 Windows 盘容量假装客端已具备可写存储。
  不同版本和调度下回调次数可能变化；没有登录、进入世界或连上 `nlk`。

### 为什么可以去 Java，但不能只换几个导出符号

1. **系统库和可选组件**：[loader.py](loader.py) 从 ZIP 加载 AArch64 ELF，按 `DT_NEEDED`
   解析包内库。常规的 ABS64、GLOB_DAT、JUMP_SLOT、RELATIVE 重定位可以把调用指向
   客端跳板。[runtime.py](runtime.py) 在跳板处处理选定的 bionic 和 NDK 接口。
   例如探测时命中了 `_ZN5tracy15StartupProfilerEv` 和 `_ZN5tracy13SetThreadNameEPKc`，
   避免启动分析线程和约百万次时钟查询。库内直接分支不经过重定位，不能用这种方式全面替换。
2. **Java 调 native**：用导出的 `Java_...` 或 `RegisterNatives` 提供的函数指针。
   本样本用 `GameActivity_initializeNativeCode` 进入，不是经典 NDK 的 `ANativeActivity_onCreate`。
3. **native 调 Java**：走 [JNI 函数表](https://docs.oracle.com/en/java/javase/21/docs/specs/jni/functions.html)，
   不是按 ELF 名称解析。[jni.py](jni.py) 提供客端 JavaVM、JNIEnv、对象句柄、类、方法 ID 和
   少量明确的回调，处理 AArch64 的可变参数。查询 ID 不代表执行 Java；未支持的方法调用明确报错。
   这验证了定向路径能不用 DEX/ART，并不说明任意 Java 业务逻辑都能省掉。

### 兼容范围和边界

- [scheduler.py](scheduler.py) 在一个 Unicorn CPU 上轮转执行，保存独立栈、TLS、errno 和寄存器。
  有限的虚拟时钟、互斥锁、条件变量和同步 UI 回调用于启动；[polling.py](polling.py) 只处理
  进程内管道和有限的 poll / epoll。网络始终离线，不访问 Windows 网络接口，不启动第三方 SDK。
- [package_info.py](package_info.py) 按样本的 DEX 契约读取 APK v1 签名块中的实际签名者证书，
  计算 [Android Signature.hashCode](https://android.googlesource.com/platform/frameworks/base/+/refs/heads/main/core/java/android/content/pm/Signature.java)
  元数据，不做签名验证。设备 ID 每次运行重新生成，不取 Windows 设备标识。
- [assets.py](assets.py) 对 `copyInnerAssetDir` 建立只读路径映射。本例 132 项、约 405 MiB，
  读取时才解压。不向宿主文件系统转发客端路径。普通资源打开复用同一 ZIP 索引；
  `assets` 包含未命中查询，`asset_opens` 才是命中数。
- [angle.py](angle.py) 将原生窗口映射为离屏表面。只桥接用到的 EGL 和部分 GL 状态、清屏、
  能力查询等接口。没有完整的着色器、纹理上传、绘制和输入支持。客端仅接收不透明句柄。
- [Unicorn](https://www.unicorn-engine.org/) 做 ARM64 到宿主 CPU 的动态翻译，不是整机虚拟机。
  Python 跳板、单调分配堆和简化的线程同步只适用于短时探测。不能从这次启动推断可玩帧率。

下一步应给应用目录增加隔离的写时复制层和配额，让容量查询、文件操作和持久化语义一致；
继续以实际调用补图形接口，并用非纯色读回验证内容绘制。
