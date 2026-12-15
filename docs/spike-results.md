# M0 验证结果

对应 [design.md §12](design.md)。每项写明：日期、机型与系统版本、dev 版本号、做法、结论、证据文件。

| # | 问题 | 状态 | 结论 |
| --- | --- | --- | --- |
| 1 | dev libmc.so 在自建宿主中能否离线直接进入指定世界 | **通过（模拟器）** | 跳过 `unisdkInit`，经 Python 桥 `play_world` 离线进世界，见下方记录 |
| 2 | MCDevLink 放进同一 App 的 `:agent` 进程、连接自建宿主的 `:game`（同 uid、不同进程）是否稳定 | 部分通过 | 自建宿主中跳过 SDK 后 Safaia 可用（shell 进程连接，40 秒 0 断开）；`:agent` 进程内待验证 |
| 3 | 加载 libmc.so 前 `Os.setenv`，游戏内 Python 2 的 `os.getenv` 能否读到 | 待验证 | |
| 4 | 待命页在前台时启动 `:game` 是否不受限；`setShowWhenLocked` 锁屏表现 | 待验证 | |
| 5 | PixelCopy 在 `:game` 中抓 dev 版 Surface 的效果 | 待验证 | |
| 6 | Safaia 除日志（协议 4）外是否有执行或重载类消息 → 执行通道选 A 还是 B | 有线索 | 发现 protocol 7 的命令/结果消息（`cmd: world`），还需摸清支持的 `cmd` |
| 7 | （限时）PC 直连不稳定的原因 | 待验证 | 工具：`nl_spike_safaia_capture` + Wireshark + ping |
| 8 | 原地加载已安装的 `com.netease.mctest`：能否拿到代码和资源；从另一个包的 `nativeLibraryDir` 加载 `libminecraftpe.so` 是否被 linker namespace 拦截 | **通过（模拟器）** | 用 DexClassLoader 加薄子类，不需要 `createPackageContext`；引擎能启动，停在网易 SDK 初始化，见下方记录 |

## 桌面静态分析（2026-12-16，dev 3.10.100.301421）

不需要真机，只读 `local/apk/` 中的参考包得出：

- **第 1 项线索**：dev 版 `MainActivity.onCreate` 会读取 intent extra **`params`**，交给 `nativeLaunchCommand`；`getDataString()` 则交给 `nativeProcessLaunchType`。Java 代码里没有任何地方填写 `params`。`libminecraftpe.so` 中搜不到 `config=`、`dev_config`、`cppconfig`、`safaia`，说明 dev 配置和 Safaia 大概率在加密的 Python 资源里处理。PC 端 MCDK 用命令行 `config="<路径>/dev_config.cppconfig"` 启动游戏，因此第一个要试的是 `params = config="..."`。宿主待命页已提供 `params` 输入框。
- **第 8 项依据**：`MainActivity` 是 public，继承 `com.google.androidgamesdk.GameActivity`，`onCreate` 为 public，没有 final 方法，可以写薄子类。静态初始化会自行 `System.loadLibrary`：`c++_shared`、`maesdk`（可选）、`HttpClient.Android`、`PlayFabMultiplayer`、`fmod`、`minecraftpe`。
- `onCreate` 的值得注意的调用：`SplashScreen.installSplashScreen`、`initLibHTTPClient`、`nativeWaitCrashManagementSetupComplete`、`FMOD.init`、`setupCrashHunter`、`nativeCopyInnerAsset`、`unisdkEnvInit`、`ngpushInit`、`showlogoview`。如果 intent 带 `MAIN` + `LAUNCHER` 且不是任务根，它会直接 `finish()`。宿主启动时不带这两项。

## 真机验证方法（宿主 App）

`android/` 构建出的 `app-debug.apk` 安装后：

1. 待命页显示检测到的 dev 版、版本是否已适配、签名，以及 `libminecraftpe.so` 是否存在。确认后才能启动。
2. 点"启动游戏"，每次都会结束旧的 `:game` 进程并新建会话目录 `Android/data/dev.netherlink/files/sessions/<id>/`。
3. 游戏进程把每个阶段写进 `bootstrap.jsonl`（同时输出到 logcat，tag 为 `NetherLink`）：`factory_entered` → `env_applied` → `game_loader_created` → `host_class_loaded` → `activity_constructed`（附 `/proc/self/maps` 中引擎库的实际路径）→ `attach_base_context` → `resources_attached` → `on_create_enter` → `on_create_exit` → `on_start` / `on_resume`。失败时记录 `factory_failed`、`resources_failed`、`on_create_failed` 或 `uncaught_exception`，并附完整的 cause 链。
4. 回到待命页即可看到最近一次的记录（可选中复制）；也可以用 USB 文件传输从上面的会话目录取出。

## 记录

### #1 离线直接进入指定世界：通过（2026-12-16，模拟器，方案 A）

- 背景：dev 版每次启动都要接受网易用户协议并登录网易账号，无法用于无人值守的自动化。决定**在网易 SDK 初始化前接管**。
- 做法（都在薄子类 `NlGameActivity` 中，不整体替换 `MainActivity`）：
  - 覆盖 `unisdkInit()`：它由 native 登录流程通过 JNI 回调，负责投递 `SdkBase.ntInit`。覆盖后直接返回 `true`，不初始化网易 SDK，也就不会出现协议和登录界面。
  - 覆盖 `setRuntimeMsg()`：在其中识别 `engineIsReady`，并把 `top_screen` 的变化记为证据（处理后仍交给父类）。
  - 覆盖 `tick()`：在其中驱动 `OfflineLauncher`（先调用父类）。
  - Python 桥：`libnetherlink_game.so` 由游戏类加载器加载，与引擎处在同一个 linker namespace。它用 `dlopen(RTLD_NOLOAD)` + `dlsym` 取出 dev 版导出的 `Java_com_mojang_minecraftpe_MainActivity_nativeJsCall`。回调对象 `com.facebook.react.bridge.Callback`（`Result(int,String)`、`Reject(int)`）由 NetherLink 自带，dev 版 APK 里没有这个类。
  - 离线进世界的步骤：`probe`（`eval True`，引擎刚就绪时会先 reject 两次）→ `hide_launcher`（可选）→ `start_world`（`execfile`：`world.create_world` / `set_world_info` / `application.instance.InitOfflinePlayer` / `engine_notify_handler.instance.set_offline_start('1')` / `world.play_world`，只提交一次）→ `confirm_in_world`（`clientlevel.get_level_id()`）。
- 结果：`engine_ready` → `probe` 通过 → `start_world` 通过 → 约 17 秒后 `confirm_in_world` 通过 → `offline_world_entered`。界面依次为 `world_loading_progress_screen - local_world_load` → `in_game_play_screen` → `hud_screen`。截图显示已在创造模式平坦世界中，全程没有出现协议和登录界面。
- 结论：**不需要 `params` 或 `dev_config.cppconfig`**，通过 Python 桥离线进世界即可。`params` 那条线索保留，但不再是关键路径。

### #2 / #6 跳过网易 SDK 后 Safaia 是否可用：通过（2026-12-16，模拟器）

- 做法：游戏在世界中时，用 adb 把 `nl_spike_safaia_capture`（arm64，模拟器经翻译运行）推到 `/data/local/tmp`，以默认配置运行 40 秒（这一步只用于开发验证）。
- 结果：会话 `connected` → `ready`，`client_name = "NetherLink"`（就是离线玩家名），40 秒内断开 0 次。
- **新发现：protocol 7 是"命令 / 结果"形式的消息**：`{"cmd": "world", "result": {"world": {}, "platform": "android", "addon": {}}}`。说明 Safaia 有命令通道，下一步要弄清它支持哪些 `cmd`（是否包括执行代码和重载），这决定执行通道选 A 还是 B。
- 尚未覆盖：游戏空闲时没有日志输出，所以 logs 为 0。需要用会产生日志的操作（例如执行 `print`）验证日志推送。另外这次是 shell uid 的独立进程连接游戏，放进同一 App 的 `:agent` 进程后还要再验证一次。

### #8 原地加载已安装的 dev 版：通过（2026-12-16，模拟器）

- 环境：AVD `Android_API35_x86_64`（Google APIs，Android 15），`libndk_translation` 运行 arm64；dev 3.10.100.301421 通过 adb 安装。
- 宿主 APK 必须带 arm64-v8a 原生库（`libnetherlink_agent.so`），系统才会把宿主进程当作 arm64 启动；否则 x86_64 进程无法加载 arm64 的引擎库。真机上没有这个问题。
- 结果：
  - 游戏类加载器 `[宿主 base.apk, dev base.apk]` 加载类约 0.7–1.0 秒；
  - `/proc/self/maps` 确认 `libminecraftpe.so`、`libc++_shared.so`、`libfmod.so`、`libHttpClient.Android.so` 都从 dev 版的 `nativeLibraryDir` 加载（nativeloader：`using isolated ns clns-8`），**没有**被 linker namespace 拦截；
  - ResourcesLoader 挂载成功；dev 版 `MainActivity.onCreate` 完整走通，`onStart`、`onResume` 正常；
  - 引擎正常启动：`JNI_OnLoad`、`android_main`、`MinecraftGame::init`、`graphics context was gained`、`login state 0→…→8`、`LaunchScriptStage RealInitUnisdk`。
- 宿主为适配 dev 版代码做的调整（都已落地在 `android/`）：

  | 问题 | 处理 |
  | --- | --- |
  | `GameActivity` 是 `AppCompatActivity`，要求 AppCompat 主题 | 运行时读取 dev 版 Manifest 中 `MainActivity` 的主题 ID，在 `super.onCreate` 前 `setTheme` |
  | `CocosWebView` 需要 `${applicationId}.provider` | 声明同名 provider（占位实现）与相同的 `FILE_PROVIDER_PATHS` |
  | 推送 SDK 校验 `PushService` 声明，失败就 `finish` 并自杀 | 按 dev 版原名声明 `PushService`、`mcPushClientReceiver` 及 ngpush 权限，组件工厂实例化为空实现 |
  | `registerReceiver` 缺少 `RECEIVER_EXPORTED`（Android 14 + targetSdk ≥ 34 的规则） | 宿主 targetSdk 对齐 dev 版的 28（minSdk 28；运行时检查 Android 11+） |
  | `SetImageBitMap` 通过 Application 的 Resources 读取 dev 版资源 | ResourcesLoader 同时挂到 `:game` 进程的 Application |
  | `SdkNetease.init` 通过 PackageManager 读取宿主 application meta-data，为 null 时崩溃 | 声明不含凭据的 meta-data；`product_id`、`client_key` 不写入仓库 |
  | 崩溃 SDK 的模拟器检测 `checkBlueStacks` 偶发卡死（fork 的子进程不退出） | 启动看门狗：主线程连续约 6 秒停在该方法时，结束本进程的子进程，并记录 `workaround_check_bluestacks` |

- **当前停在**：`MpayApi` 初始化时用 `getIdentifier(名称, "string", 宿主包名)` 查 dev 版的字符串资源。dev 资源表的包名是 `com.netease.mctest`，因此返回 0，触发 `Resources$NotFoundException: String resource ID #0x0`。
- **关键观察**：官方 dev 版自己启动后，第一屏是网易《用户协议与隐私政策》，需要用户接受，后面大概率还有登录。也就是说，"官方流程"本身就要走网易 SDK 的初始化与登录。继续沿薄子类路线，就要逐个适配 mpay、unisdk 的宿主假设（包名、资源、meta-data、凭据），最终还要面对登录；或者改为在 SDK 初始化前接管流程，像 mcpywrap 那样离线进世界。这是下一步需要决定的方向。
- 证据：`local/runs/2026121*-*/`（logcat、阶段记录、截图，不入库）；开发脚本 `tools/dev/emu_run.py`。

<!-- 按下面的格式追加：

### #6 Safaia 消息类型（2026-12-xx）

- 设备：xxx，Android xx；dev 版本：x.x.x
- 做法：……
- 结果：frames_by_protocol = {...}
- 结论：……
- 证据：captures/xxx.jsonl
-->
