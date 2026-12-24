# Win64 上直接跑 ARM64 APK 原生代码

独立实验，不接入发布包或 `nlk`。**不是通用 APK 启动器，也还不能运行游戏到首帧**。
只传入可信的本地 APK。宿主不转发 Android 系统调用，不启动 AVD、ADB、JVM 或 ART，
不修改源 APK，不向其他进程注入代码。它不是针对恶意 APK 的安全沙箱。

## 复现（在仓库根目录执行）

Windows x64，实测 Python 3.13 x64。运行只需要两个 Python 包；使用下面的隔离目录，不写全局 Python 环境。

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
Get-Content -Raw "$work/report.json" | ConvertFrom-Json | Format-List blocked,lr,assets,overrides,distinct_calls
python "$src/test_host.py" -v
```

测试中的三个 APK 用例只在设置对应环境变量后启用。引擎回归用例验证当前样本的已达边界，
不是把工作线程阻塞当成启动成功。其他版本可能需要更新方法签名、依赖和断言。
`engine` 不带选项只运行构造、主库 `JNI_OnLoad` 和两个版本查询；`--activity` 还会等到
GameActivity 工作线程就绪后返回。`--probe` 在此基础上继续调度工作线程，输出首个阻塞点，
并且仅这个模式会在 ELF 重定位时替换可选 Tracy 分析器的启动、关闭和线程命名调用。
`logs` 保存原始格式串，`methods` 是查过的 ID，`invoked` 才是实际尝试的 Java 方法。

## 实测与结论

- NetherLink 0.1.2：26 个构造函数、JNI 1.6，原生返回版本、`arm64-v8a` 和未启动的 agent 状态。没有启动联网服务。
- 开发版 3.10.100.301421：APK 内只有 ARM64 库。递归装入主库和 8 个包内依赖，执行
  1,002,794 条重定位和 1,519 个构造函数。主库 JNI 1.4，两个版本方法返回
  `1.21.130` / `3.10.100.301421`。GameActivity 动态注册 24 个方法，创建工作线程并完成就绪握手。
- 继续执行时出现原生 `android_main starting` 日志，读到 APK 的
  `assets/assets/bootstrap.json`（290 字节）。截至首次阻塞，查询过 292 个不同的方法 ID，
  实际尝试调用 35 种方法（含未实现的 `HardwareInformation.getSecureId()Ljava/lang/String;`）。
  不读取 Windows 设备标识。没有观察到游戏首帧、进世界或 `nlk` 上线。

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

### 边界

[Unicorn](https://www.unicorn-engine.org/) 负责 ARM64 → 宿主 CPU 动态翻译，仍是 CPU 模拟器，
不是整机虚拟机。当前按短时探测设计：普通 ELF64 RELA、单调分配堆、一个协作式工作线程、
简化的锁和本地引用、虚拟 CPU 信息及只读 APK 资源。部分系统调用只返回空值或失败，
没有可写 Android 文件系统；不加载完整的 Java SDK，也没有通用 Android 服务。
不要把 Python 跳板的性能外推为游戏可用帧率。

后续优先验证独立的本地应用数据目录和设备信息接口契约，再做多线程调度、
Looper/Surface 生命周期和 EGL/GLES 到 Windows 图形后端的对接。不要给所有未知 JNI 调用统一返回成功。
