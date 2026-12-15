# M0 验证结果

对应 [design.md §12](design.md)。每项写明：日期、机型与系统版本、dev 版本号、做法、结论、证据文件。

| # | 问题 | 状态 | 结论 |
| --- | --- | --- | --- |
| 1 | dev libmc.so 在自建宿主中能否离线直接进入指定世界 | **通过（模拟器）** | 跳过 `unisdkInit`，经 Python 桥 `play_world` 离线进世界，见下方记录 |
| 2 | MCDevLink 放进同一 App 的 `:agent` 进程、连接自建宿主的 `:game`（同 uid、不同进程）是否稳定 | 部分通过 | 自建宿主中跳过 SDK 后 Safaia 可用（shell 进程连接，40 秒 0 断开）；`:agent` 进程内待验证 |
| 3 | 加载 libmc.so 前 `Os.setenv`，游戏内 Python 2 的 `os.getenv` 能否读到 | 待验证 | |
| 4 | 待命页在前台时启动 `:game` 是否不受限；`setShowWhenLocked` 锁屏表现 | 待验证 | |
| 5 | PixelCopy 在 `:game` 中抓 dev 版 Surface 的效果 | 待验证 | |
| 6 | Safaia 除日志（协议 4）外是否有执行或重载类消息 → 执行通道选 A 还是 B | **通过 → 选 A** | protocol 22/23 原生支持客户端/服务端执行代码，输出与 traceback 经 protocol 4 回传；不需要自建 `nl_probe` |
| 7 | （限时）PC 直连不稳定的原因 | 待验证 | 工具：`nl_spike_safaia_capture` + Wireshark + ping |
| 8 | 原地加载已安装的 `com.netease.mctest`：能否拿到代码和资源；从另一个包的 `nativeLibraryDir` 加载 `libminecraftpe.so` 是否被 linker namespace 拦截 | **通过（模拟器）** | 用 DexClassLoader 加薄子类，不需要 `createPackageContext`；引擎能启动，停在网易 SDK 初始化，见下方记录 |
| 13 | 息屏或用户在用别的应用时，游戏能否继续运行（虚拟屏） | **不可行** | 应用创建的虚拟屏是不可信显示，启动 Activity 需要系统级权限，见下方记录 |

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

### #13 游戏在虚拟屏上运行（息屏或用户在用别的应用时 AI 仍可操作）：不可行（2026-12-16，模拟器 Android 15）

- 目标：agent 创建私有离屏虚拟屏（`DisplayManager.createVirtualDisplay`，输出到自己的 `ImageReader`），把游戏启动到这块屏上，使游戏不受手机真实屏幕和前台应用的影响，同时直接拿到渲染画面。
- 结果：
  - 虚拟屏创建成功（display=2，1280×720）；
  - 用 `ActivityOptions.setLaunchDisplayId` 启动游戏时被系统拒绝：`Permission Denial: starting Intent ... with launchDisplayId=2`；
  - 给游戏 Activity 加上 `allowEmbedded="true"` 后仍然被拒。
- 原因：
  - 应用创建的虚拟屏一律是"不可信显示"（创建者能读取其中的全部画面）；
  - 在不可信显示上启动 Activity，除了 `allowEmbedded`，调用方还必须持有 `ACTIVITY_EMBEDDING` 权限（signature|privileged），或者该 uid 已有 Activity 在这块屏上（这本身就需要先启动一次）；
  - 可信显示需要 `ADD_TRUSTED_DISPLAY`；`VirtualDeviceManager` 需要 `CREATE_VIRTUAL_DEVICE` 或系统伴侣角色。普通应用都拿不到。
- 结论：普通应用无法让游戏脱离真实屏幕运行。验证代码已撤除。
- 相关约束：
  - 游戏只有在真实屏幕上可见时才运行；
  - 真正息屏或切到后台后，渲染表面被回收、引擎暂停；
  - 只调暗屏幕不能防止 OLED 烧屏，不作为方案。

### #12 进程生命周期、保活与正式界面：通过（2026-12-16，模拟器）

- 不变量"游戏不会在没有 agent 的情况下运行"的实现见 design.md §7"进程生命周期与保活"。
- 实测：
  - 游戏在世界中时 `kill -9` agent：游戏 0.5 秒内把 agent 拉起并重新登记，运行时改连新端口（runtime_retargeted），会话保持"世界中"，之后从 PC 执行 `game.exec` 正常。没有主动拉起时，依赖系统重启约 10 秒；
  - "停止游戏"（通知按钮，同 `game.stop`）：游戏进程结束，会话记为 stopped；
  - `kill -9` 游戏：agent 立即记录退出，系统退出原因为 signaled（status 9）；
  - 重装应用（所有进程被结束）后打开：会话立即记为"与后台服务失联"，不再等待；时间线随会话持久化。
- 正式界面：
  - 首次向导三步；
  - 主页三张卡片（电脑、游戏、就绪条件，就绪项全部满足时折叠）；
  - 诊断信息。
  - 浅色与深色模式都已截图检查；设置页跳转返回后状态自动刷新。
- 扫码连接：
  - 主页与连接页都有扫码入口；
  - zxing 单独编译为 assets 中的 dex，已确认主 APK 的 9 个 dex 都不含 zxing；
  - 模拟器上解码 PC 配对窗口的整张截图，得到正确的端点，经连接页连上了 PC。
  - 相机实拍有待真机验证。
- 发现并修正：
  - 底部栏里的占位 `View` 用 wrap_content 时会占满可用高度，导致滚动区高度为 0；
  - `GradientDrawable` 的描边透明度与填充不同时，会把轮廓透明度报成 0，系统因此不画阴影；改为自己提供 `ViewOutlineProvider`，并关闭内容容器的 `clipToPadding`，阴影才不会在两侧被切掉。

### #11 PC ↔ agent 局域网链路：通过（2026-12-16，模拟器 + Windows 单元测试）

- 分层（design.md §5）：
  - L1 `TcpTransport`：设备拨号，PC 监听，手机不开放端口；
  - L3 `MuxSession`：mux 帧，5 秒心跳，15 秒无流量判定断开，PING 载荷带时间戳用于测 RTT；
  - L4 `RpcPeer`：对称 JSON-RPC，回调恰好一次，超时、断线都以明确的错误结束。
  - L2 Noise 尚未加入（第 4 步）。目前只开放 control 通道，其他通道在打开时以 `not_implemented` 拒绝。
- 握手：设备的第一条请求为 `link.hello{protocol, token, device{id,name}, agent_version}`。
  - 令牌不符返回 `device_not_paired`，设备随即停止重试；
  - 协议版本不符返回 `protocol_error`；
  - 10 秒内没有 hello 的连接会被关闭。
  - 令牌是配对之前的过渡认证。
- 设备侧：
  - `PcLink` 按指数退避重连（1 秒到 30 秒）；
  - `AgentService.ACTION_CONNECT_PC{endpoint, token}` 把设置保存在私有目录，服务重启后自动重连；
  - 设备 ID 首次使用时随机生成，不使用硬件标识。
  - agent 提供的方法：`agent.status`、`game.exec{side, code, timeout_ms}`、`game.ping`。
- PC 侧：
  - `DeviceHub`（`src/host/core`）按设备 ID 登记，同一 ID 的新连接替换旧连接；
  - 请求不指定设备时，要求恰好一台设备在线；
  - 开发工具为 `nl_link_console`（`tools/dev`），供 `nlk daemon` 落地之前使用。
- 结果：
  - Windows 单元测试 `link_session_tests` 连续 15 次通过。覆盖 RpcPeer 语义、心跳超时、握手与拒绝、PC 重启后重连、设备替换，以及完整链 DeviceHub → PcLink → RuntimeHub → 假运行时。
  - 模拟器（宿主监听 `127.0.0.1:47100`，设备拨号 `10.0.2.2:47100`）：
    - `agent.status`、`game.ping`、客户端 `1+1`、服务端 `print`（stdout）、`1/0`（结构化异常，退出码 6）、多行文件执行全部正确，单次往返 11–130 ms；
    - PC 端重启后，设备第 4 次拨号重新上线；
    - 心跳测得 RTT 4 ms；
    - 杀掉 `:agent` 进程后，服务按保存的设置自动重连。
- 已知限制：
  - `:agent` 重启后，运行时接入点换了端口和令牌，正在运行的游戏连不回来，请求明确返回 `game_not_running`，需要重新启动游戏（由 M1 第 4 步的 `nlk launch` 处理）；
  - 真机上 PC 需要监听 `0.0.0.0`，并在防火墙放行专用网络。

### #10 agent 前台服务接入运行时：通过（2026-12-16，模拟器）

- 结构：`AgentService`（`:agent` 进程，前台服务）加载 `libnetherlink_agent.so`。原生 io 线程上运行 `RuntimeHub`（`src/agent/core`，与平台无关，Windows 上有单元测试）。
  - `RuntimeHub` 在本机回环的临时端口上监听；每次启动游戏前，`GameLauncher` 调用 `openRuntimeSession()` 生成新令牌，连同端口交给 `:game`；
  - 运行时的 hello 必须带正确令牌，否则连接被拒；新会话会替换旧连接；超时与断线都以明确的错误结束请求。
- 启动游戏由 `AgentService.ACTION_LAUNCH_GAME` 完成（待命页只转发）。用户确认记录改为文件存储，避免多进程下 SharedPreferences 的缓存问题。
- PC 链路就绪前的本机入口：`AgentService.ACTION_REQUEST`（不导出），开发工具为 `tools/dev/agent_request.py`。
- 结果：
  - agent 启动并监听（端口 51283）→ 开会话并启动游戏 → 运行时连接、认证 → 离线进世界；
  - `ping`、客户端 dict、服务端 list 加 `stdout`、`1/0` 的结构化异常，全部经 agent 正确返回。
- 同时去掉了离线启动中的 `hide_launcher` 步骤：它把启动器界面藏起来，导致进世界前、以及退出世界后一直黑屏。去掉后，退出世界会回到正常的启动画面。

### #9 注入式游戏内运行时 `_netherlink`：通过（2026-12-16，模拟器）

- 动机：Safaia 的 22/23 只有日志输出，没有结构化返回值，靠解析日志做结果回传不可靠。
- 做法：引擎就绪后、进入任何世界之前，用 `nativeJsCall` `execfile` 安装 `android/app/src/main/resources/netherlink/nl_runtime.py`，把 `sys.modules['_netherlink']` 装进全局 Python 虚拟机。它不是 Mod，不进入任何行为包。
  - 连接：模块主动连接本机回环端口，hello 消息里校验会话令牌，断线自动重连。分帧与 `nl_proto` 相同（u32 BE + JSON-RPC 2.0）。方法：`py.exec{side, code}`、`runtime.ping`。
  - 调度：依据子代理对 ModSDK 3.10.100.299889 源码的分析——ModSDK 的 system（包括 safaia）随世界创建和销毁，是 per-world 的；全局存在的是原生 notify 和全局事件总线。
    - 客户端：`notify.register_handle('on_tick_update', …)`，原生、全局，没有世界时也触发，从不注销；
    - 服务端：安装时注册 `common.eventUtil.instance.ListenForEngineServer('OnScriptTickServer', …)`，作为永久处理器挂在全局事件总线上，卸载世界时不会清除；
    - 兜底：宿主经 `nativeJsCall` 周期性调用 `pump()`，或 Safaia 的 `RunInServer`。
  - socket 线程只负责入队，不调用游戏 API，也不阻塞。游戏状态只在客户端 tick 中采集。世界卸载时，服务端队列里的任务立即以 `game_world_not_ready` 失败。不从非游戏线程调用 `AddTimer`（`TimerManager` 是无锁的 heapq）。
  - 执行语义参考 MCDevTool：JSON 安全的值转换，先按表达式求值、再按语句执行并读取 `_result`。改进：客户端和服务端各有独立的命名空间；捕获 stdout/stderr（上限 256 KiB）；连 `BaseException` 也捕获。结果包含 `ok / value / repr / type / stdout / stderr / exception{type,message,traceback} / duration_ms / queued_ms`。
- 测试：设备侧测试对端 `nl_spike_runtime_server`，命令脚本为 `tools/dev/probes/runtime_commands.txt`。
- 结果（全部通过，failures 0）：

  | 场景 | 结果 |
  | --- | --- |
  | 安装 | `tick_source = notify`，`server_source = event_bus`，宿主不再 pump |
  | 进世界前 | 客户端 `1 + 1` → `2`（往返约 36ms）；服务端明确报 `game_world_not_ready` |
  | 世界中 | 双端 ModSDK API 正常；服务端命名空间持续存在（`x = 41` → `42`，再 `x + 100` → `141`）；中文、tuple、不可序列化对象、`print`、异常都结构化返回 |
  | 退出世界 | 运行时仍在线，客户端照常执行，服务端正确拒绝 |
  | 经运行时重新进世界 | 需要等世界保存、卸载完成（约 15 秒；关卡 ID 变空后立刻调用 `play_world` 会返回 False）。重进后服务端永久处理器仍然生效，`x_survived = 41`（命名空间跨世界保留） |
  | 连接 | 全程只连接过 1 次，没有断开 |

- 性能：模拟器在 ARM 翻译下只有约 15 tick/秒，世界中的排队延迟为 200–900ms；真机预计会明显更低。
- 结论：**执行通道改为注入式运行时**，Safaia 的 22/23 只作为没有运行时时的兜底。另外发现 dev 版自带 `agent/`（网易的 LLM agent socket 运行时，端口 14520，只在 modpc/modtest 下注册，随世界启停）：设计可作参考，端口需要避开。

### #6 Safaia 原生代码执行：通过（2026-12-16，模拟器）

- 方法：离线进世界后，在游戏内用 Python 桥执行开发探针 `tools/dev/probes/`，导出 Safaia 模块结构和协议常量；然后用 `nl_spike_safaia_capture` 按 `tools/dev/probes/safaia_run_commands.txt` 实际发送帧。
- Safaia 模块：`safaia.editor_safaia_client.mcs_safaia.MCSSafaia`（连接、命令分发、`_format_script`），`safaia.editor_safaia_common.protocol`（常量），`safaia.editor_safaia_client.file_server`（文件服务），`client.system.safaiaSysClient`（`Run`、`RunInServer`、`OnRunScriptResult`），`server.system.safaiaSysServer`（`OnRunScript`）。这些函数的字节码用 `dis` 反汇编失败，说明操作码映射被改过。
- 协议常量（`MCProtocol`）：

  | 名称 | 号 | 名称 | 号 |
  | --- | --- | --- | --- |
  | connect | 1 | ftp | 6 |
  | heart | 2 | cmd | 7 |
  | config | 3 | file_transfer | 16 |
  | message（日志） | 4 | **run_client** | **22** |
  | directory | 5 | **run_server** | **23** |
  | leave | 32 | connect_success / connect_block | 48 / 49 |

  - `CMD`（protocol 7 的 `cmd` 字段）：`world`、`addon_info`、`config_world`、`cppconfig_path`、`current_level_info`、`on_play_world`、`on_world_prepared`、`upload`、`download`、`rename`、`remove`、`unzip_sync_zip`、`sync_pack_md5`、`sync_data_end`、`uidebuger_call`。
  - `FileProtocol`：cmd=1、upload=2、download=3。`ConstPort`：客户端监听 26613–26622，客户端文件服务 23388，服务端文件服务 23377，服务端监听 27754。`Mode`：client=0，server=1。
- 实测：

  | 发送 | 结果 |
  | --- | --- |
  | 22 `print("NL_CLIENT_OK …")` | 客户端执行，输出经 protocol 4 回传 |
  | 23 `print("NL_SERVER_OK …")` | 服务端执行（`[Server][Run] ready to run script in server`），输出回传 |
  | 22/23 `GetLevelId()` | 双端都返回 `netherlink_test` |
  | 22 `raise ValueError(...)` | 完整 traceback 经日志回传 |

  共 42 条日志帧，断开 0 次。
- 行为细节：Safaia 用 `# coding=utf-8\ndef __instant__code__():\n\t<逐行缩进>\n__instant__code__()` 包装代码，并打印 `script begin/end` 横幅。**没有结构化的返回值**，只有 stdout 和 traceback。
- 对设计的影响：
  - **执行通道选 A（Safaia 原生）**，不需要自建 `nl_probe`，也不需要 `Os.setenv` 注入（第 3 项因此不再必要）。
  - `game.exec` 的结构化结果由 agent 生成包装代码：给每次请求分配 ID，捕获 `value / stdout / exception`，最后打印一行 `[NL_RESULT <id>] {json}`。agent 在日志流中按 ID 关联这一行，并把它从用户可见的日志里剥离。
  - Safaia 自带文件服务（上传、下载、解压、MD5），可以作为 Mod 同步落地到游戏侧的候选方案。不过 agent 与游戏同 uid，也可以直接写游戏的数据目录，这一点到 M3 再定。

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
