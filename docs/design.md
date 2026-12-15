# NetherLink 设计方案（草案 v2）

> 游戏在安卓手机上运行，PC 上的 AI Agent（Claude Code、Codex 等）通过 `nlk` 命令行驱动它：唤起游戏、同步 Mod、在客户端或服务端执行 Python、拉取日志、截图。
> NetherLink 是**桥**，不是安卓上的工作台：源码、构建、日志归档和 AI 都在 PC 上。

## 0. 版本说明

| 版本 | 变化 |
| --- | --- |
| v0 | 以 ADB 为主干（已放弃） |
| v1 | 不使用 ADB；第一版只做局域网；远程中转只预留入口 |
| v1.1 | 实测 PC 直连手机游戏不稳定、手机本机连接稳定 → 游戏协议全部在手机端终结 |
| **v2** | **与 MCDK 解耦，是同级项目**；**以 CLI 为主力接口（`nlk.exe`），不以 MCP 为中心** |

## 1. 定位

- **MCDK**：负责 PC 侧的游戏开发和测试。
- **NetherLink**：负责安卓侧，与 MCDK 同级、互不依赖。不复用 MCDK 的调试 MOD、IPC 协议和命令名，也不要求 MCDK 做任何改动。
- **AI Agent 不在安卓上。** Claude Code、Codex 等主力 agent 都在 PC 上运行，所以必须有"PC 命令行 ↔ 手机游戏"这一层对接，这就是 NetherLink 本身。

参考来源：

- **mcpywrap-android**：自建宿主加载游戏原生库；会话状态以实际证据为准，不靠计时器；`request_id` 幂等，中断后不重放；`needs_user_action`；单独的 `:game` 进程；前台服务和厂商限制的处理经验；`host_debug` 的执行语义（表达式求值、`_result`、输出截断）。
- **MCDevLink**（submodule）：Safaia 协议后端，只在手机端使用。
- **MCDevTool**：只参考 CMake 组织方式和 C++20 代码风格。

## 2. 已定决策

1. Safaia 在安卓 dev 版生效，加载 dev 版发行的 libmc.so 即可，不需要注入。
2. 不使用 ADB；第一版只做局域网。
3. 远程中转（手机和 PC 不在同一网络）只预留框架和入口，不做实现。
4. 游戏协议只在手机本机处理，跨设备链路上只传 NetherLink 自己的命令和事件。依据：实测 PC 直连手机游戏不稳定，手机本机连接稳定。
5. **CLI 优先**：`nlk.exe` 是主力接口，按"给 AI agent 用的现代 CLI"来设计。MCP 不在第一版范围内（§4.7）。

## 3. 总体架构

```text
PC（Windows / MSVC）
┌───────────────────────────────────────────────────────────────┐
│ Claude Code / Codex / 终端 / CI 脚本                            │
│     │ 普通进程调用：参数 + stdout JSON + 退出码                  │
│ nlk.exe（每次调用都是短命进程）                                  │
│     │ 命名管道 \\.\pipe\netherlink-<用户>（只允许当前用户访问）   │
│ nlk daemon（常驻，按需自动拉起）                                  │
│   ├─ 设备链路：配对、发现、重连、续接                             │
│   ├─ 日志镜像：持续写入 <project>/.netherlink/sessions/<id>/      │
│   ├─ SyncEngine、截图落盘、操作表（request_id → 结果）           │
│   └─ Link: Mux ◄ Secure(Noise) ◄ Transport                     │
└──────────────────────────┬────────────────────────────────────┘
                           │ 局域网 TCP（v1），设备主动拨号；未来可换中转
┌──────────────────────────▼────────────────────────────────────┐
│ Android：NetherLink App                                         │
│  :agent  前台服务  libnetherlink_agent.so（C++20）               │
│    ├─ Link（与 PC 同一份代码）                                   │
│    ├─ GameBridge：MCDevLink Safaia ＋ 执行通道（§8），只在本机    │
│    ├─ 日志环形缓冲（带序号，供断线续传）                          │
│    └─ 文件仓库与快照、logcat、进程退出证据                         │
│  :game   加载 dev libmc.so；PixelCopy；生命周期                   │
└───────────────────────────────────────────────────────────────┘
```

**为什么要有常驻 daemon**：CLI 每次调用都是一个新进程，但设备链路、日志镜像、断线续接需要一直在线。做法和 `adb server`、`docker` 一样：`nlk` 发现 daemon 不在时自动在后台拉起，然后把命令交给 daemon 执行。用户和 agent 都不需要手动管理它。

## 4. CLI 设计（主力接口）

### 4.1 面向 agent 的约定

| 约定 | 内容 |
| --- | --- |
| 输出 | `--json`（或环境变量 `NLK_JSON=1`）时，stdout **只输出一个 JSON 对象**；流式命令输出 NDJSON（每行一条）。给人看的提示一律写到 stderr，两者不混用 |
| 大数据 | 截图、完整日志、同步报告写成文件，JSON 里只返回路径。agent 用自己的文件工具去读 |
| 退出码 | 固定含义（§4.4），agent 可以只看退出码做分支判断 |
| 非交互 | 不弹出任何提示，不读取 stdin（除非显式传 `-`）。所有等待都带 `--timeout` |
| 幂等 | 有副作用的命令可以传 `--request-id`；用同一个 ID 重试时返回原结果，不会重复执行 |
| 等待 | `--wait <条件>` 把"做完并等到某个状态"合成一条命令，agent 不需要自己写轮询 |
| 自描述 | `nlk guide` 输出给 agent 看的使用说明；`nlk schema --json` 输出命令、参数和输出结构的机器可读描述 |
| 上下文 | 像 git 一样，从当前目录向上查找 `.netherlink/` 确定项目；设备用 `-d <名称或ID>` 选择，只有一台在线时可以省略 |

### 4.2 命令

| 命令 | 作用 | 关键参数 |
| --- | --- | --- |
| `nlk pair` | 输出配对 URI 和终端二维码，等待手机完成配对 | `--name`、`--timeout` |
| `nlk devices` | 已配对设备及在线状态、链路质量 | |
| `nlk doctor` | 检查防火墙、网络、App 版本、dev 库、后台启动条件等 | `-d` |
| `nlk launch` | 唤起游戏并进入世界 | `--world`、`--fresh`、`--wait process\|world\|none`、`--timeout` |
| `nlk stop` | 保存退出 | `--no-save`、`--timeout` |
| `nlk status` | 当前会话的时间线证据 | |
| `nlk sync [dir]` | 增量同步 Mod，自动判断重载方式 | `--reload auto\|none\|python\|addons`、`--dry-run` |
| `nlk exec` | 在客户端或服务端执行 Python | `--side client\|server`、`-c <代码>` / `-f <文件>` / `-`、`--timeout` |
| `nlk reload` | 重载 | `python\|addons\|world` |
| `nlk logs` | 查询或跟随日志；**可以在匹配到指定内容时直接返回，作为测试断言** | `--source game\|engine\|all`、`--grep`、`--since`、`--tail`、`--follow`、`--until <正则>`、`--timeout` |
| `nlk shot` | 截图并保存到文件 | `-o`、`--scale`、`--format png\|jpg` |
| `nlk test` | 运行约定格式的测试入口并汇总结果（M3） | `--repeat`、`--until` |
| `nlk daemon` | `start\|stop\|status`，一般不需要手动调用 | |
| `nlk guide` / `nlk schema` | 自描述 | `--json` |

典型的 agent 工作流：

```powershell
nlk sync .\mods\MyMod --json
nlk exec --side server -f tests\spawn_case.py --json
nlk logs --grep "[NL_TEST]" --until "\"case\":\"spawn\"" --timeout 30 --json
nlk shot -o .netherlink\tmp\after.png --scale 0.5 --json
```

### 4.3 JSON 输出格式

```json
{"ok": true, "data": {"...": "..."}, "session": "s-20261216-01", "device": "pixel-lab", "elapsed_ms": 412}
```

```json
{"ok": false,
 "error": {"code": "game_not_running", "message": "No active game session on pixel-lab",
           "hint": "Run `nlk launch` first", "retryable": false, "needs_user_action": false}}
```

`nlk exec` 要把**基础设施失败**和**用户代码抛出异常**分开：链路断开、游戏没运行属于前者；代码抛出异常时外层仍是 `ok:true`，结果在 `data.result.error` 中，同时附带 traceback，退出码为 6。

### 4.4 退出码

| 码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1 | 其他错误 |
| 2 | 用法错误 |
| 3 | 设备不在线或链路不可用 |
| 4 | 游戏未运行或状态不满足 |
| 5 | 超时（包括 `--until` 没有等到匹配） |
| 6 | 执行的 Python 抛出异常 |
| 10 | 需要用户介入（锁屏、后台启动受限、需要配对等），agent 应停止重试 |

### 4.5 daemon

- 命名管道设置 ACL，只允许当前用户访问；协议与设备链路的 control 层相同（`u32 BE 长度 + JSON-RPC 2.0`）。
- CLI 与 daemon 的版本不一致时，daemon 自动退出并由新版本重新拉起。
- 没有设备在线、也没有 CLI 调用超过 30 分钟后，daemon 自行退出。
- 支持多个 agent 并发调用：同一设备的会话类操作（launch/stop/sync）串行执行，`exec`、`logs`、`shot` 可以并发。
- daemon 的启动、退出和错误写入 `%LOCALAPPDATA%\NetherLink\daemon.log`，`nlk doctor` 会读取它。

### 4.6 给 agent 的说明

仓库提供 `docs/agents.md`，`nlk guide` 输出相同内容。可以直接放进项目的 `CLAUDE.md` / `AGENTS.md`，也可以做成 skill。内容只讲工作流和约定（§4.1），不重复命令参数，参数以 `nlk schema` 为准。

### 4.7 关于 MCP

第一版不做。CLI 已经覆盖全部能力，而且 agent 可以直接组合命令、用文件工具读结果、在 shell 里写循环。如果以后确实需要 MCP，就写一个很薄的适配层，把 `nlk schema` 里的命令一对一映射成 tool，不在 MCP 里实现任何逻辑。

## 5. 链路

```text
L4 服务层   control(JSON-RPC：game.* / device.* / files.*) │ logs 事件流 │ capture │ bulk
L3 多路复用  channel id 分帧、按通道的信用窗口流控、优先级：control > exec > logs > bulk
L2 安全会话  Noise_XX_25519_ChaChaPoly_BLAKE2b（Monocypher），静态公钥在配对时互相固定
L1 传输      ITransport：TcpTransport（v1） │ RelayTransport（预留，§11）
```

- L3 帧格式：`[u32 len][u8 type][u32 channel][payload]`，type 为 `OPEN / DATA / WINDOW / CLOSE / PING`；每个通道默认 256 KiB 信用窗口，大文件同步不会阻塞执行和日志。
- 链路心跳间隔 5 秒，15 秒无响应才判定断开（容忍 Wi‑Fi 省电造成的延迟尖峰）。断开后指数退避重连，并按会话 ID 续接。
- **握手**：设备拨入后，第一条消息是设备发出的请求 `link.hello{protocol, token, device{id,name}, agent_version}`，PC 回复 `{protocol, pc{id,name}}`。令牌不符时返回 `device_not_paired`，设备停止重试；协议版本不符时返回 `protocol_error`。Noise 落地后，握手改在加密会话内进行，消息格式不变。
- **已实现（M1 第 2 步，见 spike-results #11）**：
  - L1 TCP、L3 mux（目前只开放 control 通道）、L4 对称 JSON-RPC（`RpcPeer`）、握手；
  - 设备侧 `PcLink`（指数退避重连）；
  - PC 侧 `DeviceHub`（按设备 ID 登记，同一 ID 的新连接替换旧连接）。
  - 尚未实现：L2 Noise 与配对，这一步先用过渡令牌；信用窗口与 logs/bulk 通道随 M2 的对应服务加入；按会话 ID 续接。
- agent 提供的 control 方法：
  - `agent.status`；
  - `game.exec{side, code, timeout_ms}`：原样返回运行时 `py.exec` 的结果，Python 异常放在 `result.exception` 中，不作为 RPC 错误；
  - `game.ping`。

```cpp
namespace nl::link {

// nl+tcp://192.168.1.10:47100      局域网（v1）
// nl+relay://relay.example.com/... 远程中转（预留，未实现）
struct Endpoint { std::string uri; };

struct TransportInfo {
    std::string kind;          // "tcp" | "relay"
    bool relayed = false;      // 上层据此调整截图质量、日志批量、超时
    std::chrono::milliseconds rttHint{};
};

class IByteStream {           // 已建立的双向字节流，由 asio 驱动，不自建线程
public:
    virtual ~IByteStream() = default;
    virtual void asyncRead(std::span<std::byte>, ReadHandler) = 0;
    virtual void asyncWrite(std::span<const std::byte>, WriteHandler) = 0;
    virtual void close() = 0;
    virtual TransportInfo info() const = 0;
};

class ITransport {
public:
    virtual ~ITransport() = default;
    virtual bool accepts(const Endpoint&) const = 0;
    virtual void asyncDial(const Endpoint&, DialHandler) = 0;     // 设备侧；中转模式下 PC 也走这里
    virtual void asyncListen(const Endpoint&, AcceptHandler) = 0; // PC 局域网侧
};

// 按 URI scheme 注册；未注册的 scheme 返回 transport_not_available，不会悄悄改用其他方式
class TransportRegistry;

}
```

## 6. 配对、发现与多网卡

- PC 和设备各自生成长期 X25519 密钥对。PC 私钥用 DPAPI 保护；设备私钥用 Android Keystore 包装后存在私有存储中。
- `nlk pair` 输出配对 URI 和二维码：

  ```text
  netherlink://pair?v=1&pk=<PC公钥b32>&ep=nl+tcp://192.168.1.10:47100&ot=<一次性令牌>
  ```

  `ep` 可以出现多次，**未来的中转地址也写在这里**。App 扫码或粘贴后完成 Noise XX 握手并出示令牌，双方固定对方公钥，之后自动重连。
- **信标逐网卡发送**：Windows 上发往 `255.255.255.255` 的广播通常只从一张网卡出去，因此 daemon 枚举每张活动网卡，分别向各自子网的定向广播地址发送信标 `{pc_id, port, addr}`。设备只理会已配对 PC 的信标；收不到信标时（例如 AP 隔离）按记录的 `ep` 直连。
- **候选地址并发拨号**：设备对所有候选地址同时发起连接，以最先完成 Noise 握手的为准，其余立即关闭。不靠猜测哪张网卡是"正确的"。
- **身份与地址解耦**：认证只看公钥，不看 IP。地址变化后重连属于正常续接，不需要重新配对。
- **设备固定走 Wi‑Fi**：用 `Network.bindSocket` 绑定到 Wi‑Fi 网络，避免系统在 Wi‑Fi 质量差时切到蜂窝网络。有活动会话时持有 `WifiLock(WIFI_MODE_FULL_LOW_LATENCY)`。
- Windows 防火墙需要放行 daemon 在专用网络上的监听，由 `nlk doctor` 检查并提示。

## 7. 设备端：NetherLink App

| 进程 | 职责 | 语言 |
| --- | --- | --- |
| `:agent` | 前台服务；链路；GameBridge；文件仓库；本进程 logcat；`ApplicationExitInfo` | Kotlin 外壳 + `libnetherlink_agent.so`（C++20，大部分逻辑在这里） |
| `:game` | 读取启动配置 → `Os.setenv(NL_*)` → 加载 dev libmc.so；PixelCopy；退出证据 | Java（参考 mcpywrap 的 game-host，不做 Python 注入） |
| 主界面 | 配对、待命页、权限检查 | Kotlin，几个页面即可 |

`:game` 崩溃不会影响 `:agent`，agent 能把崩溃证据报回 PC。

### 游戏运行时的来源：直接使用手机上已安装的 dev 版

用户手机上本来就装着 dev 版，NetherLink **不分发、也不下载**游戏本体。参考包为 `local/apk/dev_launcher_3.10.100.301421.apk`，只放在本机用于分析，已加入 git 忽略：

| 项 | 值 |
| --- | --- |
| 包名 | `com.netease.mctest`（我的世界测试版） |
| 版本 | `3.10.100.301421`（versionCode 840301421） |
| minSdk / targetSdk | 26 / 28 |
| ABI | 仅 `arm64-v8a` |
| 原生库 | 29 个；`libminecraftpe.so` 297 MiB，另有 `libc++_shared`、`libfmod`、`libHttpClient.Android`、`libPlayFabMultiplayer`、PhysX 系列、音频与 `cc*` 系列等 |
| `extractNativeLibs` | `true`：安装后原生库会解压到该包的 `nativeLibraryDir` |
| 代码 | `classes.dex`–`classes4.dex`；Application 为 `NtSdkApplication`；游戏 Activity 为 `com.mojang.minecraftpe.MainActivity` |
| 资源 | `assets/assets/` 下约 3.5 万个文件，2.5 GiB |

这个版本号与 mcpywrap 适配的 `3.10.100.299889` 非常接近，它的 game-host 启动顺序可以作为主要参考。

**加载方式（原地引用，不复制）**：

1. 在 Manifest 中声明 `<queries><package android:name="com.netease.mctest"/></queries>`（Android 11+ 的包可见性），**不需要** `QUERY_ALL_PACKAGES`。
2. 运行时读取 `ApplicationInfo`，拿到 `sourceDir`（base.apk）、`nativeLibraryDir` 和 `versionCode`。
3. **版本固定**：只接受已适配的 versionCode，不认识的版本明确报错（`runtime_version_unsupported`），不尝试运行。
4. **代码（已实现，`android/`）**：`AppComponentFactory` 拦截 Manifest 中声明的 `com.mojang.minecraftpe.MainActivity`，构造游戏类加载器 `DexClassLoader([NetherLink base.apk, dev base.apk(+splits)], 父 = 平台加载器)`，实例化 **`NlGameActivity extends com.mojang.minecraftpe.MainActivity`**。这个薄子类只负责资源、`getClassLoader` 和生命周期证据，其余全部沿用 dev 版自己的实现。
   - 与 mcpywrap 的区别：mcpywrap 用 903 行的类**整体替换** `MainActivity`，并给几百个 native 回调写桩；薄子类只覆盖几个方法，对版本变化不敏感得多。
   - 依据：dex 分析显示 dev 版 `MainActivity` 是 public、继承 `GameActivity`、`onCreate` 为 public，且没有 final 方法。
   - 我们的 APK 不带 AndroidX，避免和 dev 版自带的 AndroidX 同名冲突。
5. **资源**：`NlGameActivity.attachBaseContext` 用 `ResourcesLoader`（API 30+）加载 dev 版 APK 的资源。
6. **原生库**：游戏类加载器的库搜索路径为 dev 版的 `nativeLibraryDir`。dev 版 `MainActivity` 的静态初始化会自己 `System.loadLibrary`（`c++_shared`、`HttpClient.Android`、`PlayFabMultiplayer`、`fmod`、`minecraftpe`）。每次启动都在全新的 `:game` 进程中进行，因为同一进程里引擎库不能被第二个类加载器再加载一次。
7. **跳过网易 SDK、离线进世界（已在模拟器上验证）**：dev 版每次启动都要接受用户协议并登录网易账号，不适合自动化。薄子类覆盖 `unisdkInit()`（不初始化 SDK），覆盖 `setRuntimeMsg()` 识别 `engineIsReady`，覆盖 `tick()` 驱动 `OfflineLauncher`：经 dev 版引擎导出的 `nativeJsCall`（Python 桥，由 `libnetherlink_game.so` 在游戏类加载器的 namespace 内 `dlsym` 取得）执行 `InitOfflinePlayer` + `set_offline_start` + `play_world`。Safaia 在这种模式下照常工作。
8. **宿主 Manifest 与 dev 版对齐**：targetSdk 28；按 dev 版原名声明 SDK 会校验的组件（`PushService` 等，实例化为空实现）、FileProvider、不含凭据的 application meta-data。细节见 spike-results #8。
9. **首次使用时向用户确认**：显示检测到的包名、版本和签名证书摘要，用户确认后记录下来。之后签名或版本变化时需要重新确认。这里的"授权"是指这一步用户确认，不是 Android 运行时权限。

dev 版更新后路径会变，所以每次启动都重新解析，不缓存绝对路径。不复制 2 GiB 资源，也不需要存储权限。

**后台启动**（没有 ADB 后最主要的难点）：Android 10+ 禁止 App 从后台启动界面。

1. **待命模式（默认）**：待命页保持前台常亮，此时启动 `:game` 属于前台启动；游戏退出后回到待命页。
2. 如果用户授予了 `SYSTEM_ALERT_WINDOW`，在后台也可以启动。`doctor` 同时检查小米 AppOp 10021 这类厂商限制。
3. 两者都不满足时返回退出码 10（需要用户介入），agent 停止重试。
4. 游戏 Activity 设置 `setShowWhenLocked` 和 `setTurnScreenOn`，agent 持有唤醒锁，锁屏时也能显示游戏（需要实测各厂商）。

## 8. GameBridge：在手机端终结游戏协议

**Safaia（日志通道）**：agent 内运行 `MCDevLink::Protocol::SafaiaService`，**配置与实测稳定时保持一致**（默认 `bindEndpoint=127.0.0.1:0`，`discoveryTargets` 为空，即枚举本机所有 IPv4）。日志写入带序号的环形缓冲，作为 `logs` 事件推给 PC；PC 重连后从上次确认的序号续传，溢出时报告丢失条数。

**执行通道（已定：注入式游戏内运行时 `_netherlink`，见 spike-results #9）**：引擎就绪、进入任何世界之前，经 `nativeJsCall` 把运行时装进全局 Python 虚拟机，不需要 Mod。它经本机回环连接 agent（令牌认证），提供结构化的 `py.exec`。客户端任务由原生 `notify` 的 `on_tick_update` 驱动，服务端任务由全局事件总线上的永久处理器 `OnScriptTickServer` 驱动，二者都跨世界存活。Safaia 的 `run_client`/`run_server`（protocol 22/23，只有日志输出、没有结构化结果）只作兜底。下面原来的 A/B 两个选项只作为背景保留。

- **A. Safaia 自带执行或重载消息**：直接使用，不需要额外组件。
- **B. 不支持时，使用 NetherLink 自己的调试包 `nl_probe`**（Python 2，网易 ModSDK 写法，与 MCDK 无关）：
  - 由 agent 在启动时自动挂到世界上，不放进用户的 Mod 目录，同步和打包都不会带上它；
  - 分客户端和服务端两个系统，各自连接 agent 的本机端口（端口和会话令牌通过 `Os.setenv(NL_PROBE_*)` 传入）；
  - socket 线程只负责收发，代码在游戏 tick 中从队列取出、在主线程执行；
  - 执行语义参考 mcpywrap `host_debug`：先尝试按表达式求值，失败再按语句执行，读取 `_result`；stdout/stderr 分别捕获并截断到 128 KiB；返回 `value / stdout / stderr / traceback`；
  - 帧格式与 L4 control 相同（`u32 BE 长度 + JSON`），在 Python 2 里也容易实现；
  - 只监听本机回环，只接受 `:game` 启动后的第一个连接、且必须携带会话令牌，`:game` 退出后立即关闭。

对 PC 暴露的命令：`game.exec{side, code, timeout}`、`game.reload{kind}`、`game.query{...}`（世界是否就绪、当前界面等，用作时间线证据）。

**线程**：MCDevLink 的核心不创建线程，由宿主调用 `Runtime::poll()` 驱动。GameBridge 单独开一个线程，每 8–16ms 调用一次 `poll()`，与链路 io 线程之间通过投递队列通信。

## 9. 各项能力的实现路径

| 能力 | 路径 |
| --- | --- |
| 唤起游戏 | `game.launch` → agent 写入启动配置 → 启动 `:game` → 时间线记录 `process_started` |
| 自动进入世界 | 优先用 dev 版的 `dev_config.cppconfig`；不行再按 spike 第 1 项的结果处理 |
| 日志 | Safaia（§8）＋ `logcat --pid=<game>`（App 可读自己 uid 的日志），分源记录游标，由 daemon 落盘 |
| 执行 Python | `game.exec`（§8） |
| 重载 | `game.reload`，由 `nlk sync` 根据变更类型自动选择 |
| 截图 | `:game` 用 PixelCopy 抓完整 Surface，按 `--scale` / `--format` 编码，走 bulk 通道，由 daemon 写入文件 |
| 停止 | 请求保存退出 → 观察世界卸载 → 超时后结束 `:game`（参考 mcpywrap 的 exit_evidence） |
| 崩溃 | `ApplicationExitInfo` 的退出原因和 tombstone 摘要，写入时间线 |

## 10. Mod 同步

PC 是唯一的数据源，设备上的内容可以随时丢弃并重建。

1. PC 生成清单 `{path, size, mtime, xxh3}`，按 mtime+size 缓存哈希；
2. agent 返回当前快照的清单；
3. 只发送差异文件（zstd 压缩，走 bulk 通道），存入设备的 `blobs/<xxh3>`；
4. agent 校验后组装出 `snapshots/<digest>/`，再原子替换 `current`；
5. 重载分类，结果写在 `nlk sync` 的输出里：
   - 只改 `.py` → `python`；
   - 改了资源类文件 → `addons`；
   - 改了 `manifest.json` 或包结构 → `requires: world_restart`，不会自动执行；
6. 运行中的会话固定使用启动时的快照，除非显式要求热更。

存储放在 App 私有目录（`filesDir/nl/`），不需要任何存储权限。

## 11. 远程中转：只预留，不实现

| 预留点 | 内容 |
| --- | --- |
| 传输接口 | `ITransport` / `IByteStream` / `TransportRegistry`；`nl+relay://` 已登记，返回 `transport_not_available` |
| 拨号方向 | 设备一律主动拨号；中转模式下 PC 也是拨号方，接口已支持 |
| 配对格式 | 配对 URI 的 `ep` 可以写中转地址 |
| 端到端加密 | 第一版就有 Noise，中转服务器只能看到密文 |
| 弱网适应 | `TransportInfo.relayed` / `rttHint` 传到服务层；截图质量、日志批量、超时都按它取值，不写死为局域网参数 |
| 断线恢复 | `request_id` 幂等、日志序号续传，局域网模式下就会用到 |
| 文档与目录 | `docs/relay-protocol.md` 只写草案；`src/link/transport/relay/`、`tools/nl-relayd/` 只放 README |

第一版不做：中转服务器、WebSocket/TLS、账号和房间管理、NAT 打洞、Linux 版 `nlk`。代码仍保持可移植：命名管道和 DPAPI 这类 Windows 专属功能放在平台抽象层后面，其余代码不直接调用 Windows API。

## 12. 首批需要验证的问题（M0 spike，按风险排序）

1. **dev libmc.so 在自建宿主中能否通过 `dev_config.cppconfig` 或启动参数，离线直接进入指定世界？**（对架构影响最大）
2. MCDevLink 在手机上"单独编译、本机连游戏 APK"已验证稳定。还要确认：放进**同一 App 的 `:agent` 进程**，连接**自建宿主中的 `:game`**（同 uid、不同进程）是否同样稳定。
3. 加载 libmc.so 前调用 `Os.setenv`，游戏内嵌的 Python 2 能否通过 `os.getenv` 读到。
4. 待命页处于前台时启动 `:game` 是否不受限；`setShowWhenLocked` 在锁屏时的表现（至少覆盖小米、华为/荣耀、OPPO/vivo 各一台）。
5. PixelCopy 在 `:game` 中抓 dev 版 Surface 的效果。
6. **Safaia 在 dev 版除日志（协议 4）外是否有执行或重载类消息**（用 MCDevLink 的 `setFrameHandler` 抓包），决定 §8 执行通道选 A 还是 B。
7. （限时排查，不阻塞）PC 直连手机不稳定的原因，见 §12.1。
8. **原地加载已安装的 dev 版**（§7）：`createPackageContext` 加 `CONTEXT_INCLUDE_CODE` 能否拿到可用的 ClassLoader 和资源；从另一个包的 `nativeLibraryDir` 用 `System.load` 加载 `libminecraftpe.so` 是否被 linker namespace 拦截。两者都不行的话，退回"首次运行时提取到私有目录"。

结果记录到 `docs/spike-results.md`。

### 12.1 直连不稳定的排查方法

每次断开都同时记录 MCDevLink 诊断事件、两端抓包（PC 用 Wireshark，手机用 PCAPdroid 这类免 root 工具）和一段持续 ping，先把断开归类。

| 假设 | 验证方法 | 能否在 PC 侧修复 |
| --- | --- | --- |
| Wi‑Fi 省电造成延迟尖峰，触发心跳或空闲超时 | 断开前后 ping 是否有 1 秒以上的尖峰；亮屏并持有 `WifiLock` 时是否改善 | 部分可以（放宽 `idleTimeout`），游戏侧的超时改不了 |
| PC 选错了通告地址或发出网卡 | 游戏回连的目标 IP、discovery 的源网卡；禁用虚拟网卡后是否稳定 | 可以 |
| 游戏 socket 绑定在特定网卡上 | 手机上 `ss -uanp` / `ss -tanp`；切换网络时是否断开 | 只能绕开 |
| 防火墙或网络类型为"公用" | 防火墙日志；改为"专用"后是否恢复 | 可以 |
| 断开后的重新发现有问题（`pauseDiscoveryWhileConnected`） | 断开后多久恢复 discovery，游戏是否响应 | 可以 |

结果只用于改进 MCDevLink 的跨设备模式，不改变第 2 节第 4 条决策。

## 13. 工程结构

```text
NetherLink/
  CMakeLists.txt  CMakePresets.json   # x64-msvc-debug/release（主力）、x64-clang-*、android-arm64-*
  cmake/
  external/MCDevLink/                 # submodule，只由 agent（Android）链接
  third_party/                        # monocypher、xxhash、zstd；asio 和 nlohmann 与 MCDevLink 用同一份
  src/
    common/      nl_common            # 结果类型、错误码、哈希、路径与 UTF-8 处理
    link/        nl_link              # 双端共用：transport/{tcp, relay(预留)}、noise、mux、rpc
    proto/       nl_proto             # 双端共用：服务消息定义、清单/diff、测试向量
    host/                             # 仅 PC
      core/      nl_host_core         # DeviceHub：设备接入点（监听、握手、按设备分发请求）
      daemon/    nl_daemon            # 设备管理、操作表、日志镜像、命名管道服务端
      sync/      nl_sync
      cli/       nlk.exe              # 参数解析、输出格式、退出码、自动拉起 daemon
    agent/                            # 仅 Android：libnetherlink_agent.so + JNI
      gamebridge/                     # MCDevLink Safaia、执行通道、日志环形缓冲
  android/                            # Gradle 工程（:agent / :game / 主界面），externalNativeBuild 指向根 CMake
  probe/nl_probe/                     # 执行通道 B 的游戏内调试包（Python 2），打包进 APK
  docs/agents.md                      # 给 AI agent 的说明，nlk guide 输出同样内容
  tools/dev/                          # 开发 NetherLink 本身的工具：emu_run.py、nl_link_console 等
  tools/nl-relayd/README.md           # 预留
  tests/  docs/
```

约定：

- 全部使用 `cxx_std_20`。MSVC 加 `/utf-8 /permissive- /W4`，CRT 策略与 MCDevTool 保持一致；NDK 版本 r27 及以上，避免依赖 `std::format`。
- 库内部不创建线程；daemon 和 agent 各自持有 io 线程，跨线程调用通过投递完成。
- `nl_link` 和 `nl_proto` 在 PC 和 Android 两端都运行单元测试；`tests/` 中提供一个 PC 进程内模拟设备的回环用例，不需要真机就能跑通链路四层。
- CLI 的输出结构和退出码有快照测试，避免无意中破坏 agent 依赖的接口。
- git 操作通过主账户的 host 调用执行。

## 14. 里程碑

| 阶段 | 交付 | 验收 |
| --- | --- | --- |
| **M0 Spike** | §12 的验证项、CMake 骨架、最小 `:game` 宿主 | 确定进世界方案、后台启动方案、执行通道 A/B |
| **M1 链路与 CLI 骨架** | `nl_link`、配对与发现、agent 前台服务、daemon 自动拉起、`nlk pair / devices / doctor`、JSON 与退出码约定；§11 的预留点一次落地 | PC 和手机自动重连；断开 Wi‑Fi 后能续接 |
| **M2 调试闭环** | `launch / stop / status / exec / logs / shot`、GameBridge、日志续传与落盘 | 双端执行代码拿到结构化结果；拔掉 PC 网线 30 秒再接回，游戏会话不断、日志不丢 |
| **M3 同步与测试** | `sync`、重载分类、`logs --until`、`nlk test`、`docs/agents.md` | Claude Code 或 Codex 只靠 `nlk` 完成"改代码 → 同步 → 热更 → 测试 → 读日志 → 截图" |
| **未来** | RelayTransport、nl-relayd、Linux 版 nlk；需要时再加 MCP 薄适配 | — |

## 15. 明确不做

- 手机上的编辑、构建、工程管理；
- 依赖或修改 MCDK；
- 让任何游戏协议跨设备传输（包括直连和字节隧道）；
- 手机在局域网上开放未加密或未认证的端口；
- 第一版的远程中转实现和 MCP；
- 以模拟玩家点击作为主要测试手段。
