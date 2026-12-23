# NetherLink 设计方案（草案 v2.2）

[桌面 GUI 提案](gui.md)：RmlUi / Vulkan 工作台、按需渲染，以及如何实时跟随外部 CLI 操作。

> 游戏在安卓手机上运行，PC 上的 AI Agent（Claude Code、Codex 等）通过 `nlk` 命令行驱动它：唤起游戏、同步 Mod、在客户端或服务端执行 Python、拉取日志、截图。
> NetherLink 是**桥**，不是安卓上的工作台：源码、构建、日志归档和 AI 都在 PC 上。

## 0. 版本说明

| 版本 | 变化 |
| --- | --- |
| v0 | 以 ADB 为主干（已放弃） |
| v1 | 不使用 ADB；第一版只做局域网；远程中转只预留入口 |
| v2.3 | **可选的 USB 路线**（§6.4）：adb reverse 只当数据线隧道用，默认关闭；局域网仍是主路线 |
| v1.1 | 实测 PC 直连手机游戏不稳定、手机本机连接稳定 → 游戏协议全部在手机端终结 |
| v2 | 与 MCDK 解耦，是同级项目；以 CLI 为主力接口（`nlk.exe`），不以 MCP 为中心 |
| **v2.2** | **新增用户调试路线**（§16）：启动原版 dev 应用（真实登录、已发布 Mod），日志与执行走 Safaia，手机端悬浮控制台 |
| **v2.1** | **调用短、关联长**：AI 每次调用都是短进程，PC 与手机的关联由 daemon 长期持有；**首次连接由 AI 发起，人只在手机上点一下**，之后每个会话零人工；CLI 约定对齐 MCDK（`wait`、日志游标、`call`） |

## 1. 定位

- **MCDK**：负责 PC 侧的游戏开发和测试。
- **NetherLink**：负责安卓侧，与 MCDK 同级、互不依赖。不复用 MCDK 的调试 MOD、IPC 协议和命令名，也不要求 MCDK 做任何改动。
- **AI Agent 不在安卓上。** Claude Code、Codex 等主力 agent 都在 PC 上运行，所以必须有"PC 命令行 ↔ 手机游戏"这一层对接，这就是 NetherLink 本身。

参考来源：

- **mcpywrap-android**：自建宿主加载游戏原生库；会话状态以实际证据为准，不靠计时器；`request_id` 幂等，中断后不重放；`needs_user_action`；单独的 `:game` 进程；前台服务和厂商限制的处理经验；`host_debug` 的执行语义（表达式求值、`_result`、输出截断）。
- **MCDevLink**（submodule）：Safaia 协议后端，只在手机端使用。
- **MCDevTool**：CMake 组织方式、C++20 代码风格，以及 MCDK CLI 面向 agent 的命令设计（`run --reuse`、`wait --after`、`logs --since/--wait-for`、`call --args`、用法错误时提示最接近的名字）。

## 2. 已定决策

1. Safaia 在安卓 dev 版生效，加载 dev 版发行的 libmc.so 即可，不需要注入。
2. 主路线是局域网，不依赖 ADB。**USB 路线可选**（§6.4）：用户打开 USB 调试并 `nlk usb on` 后，adb reverse 只当数据线隧道用；不用 adb 控制游戏、读日志或传文件。
3. 远程中转（手机和 PC 不在同一网络）只预留框架和入口，不做实现。
4. 游戏协议只在手机本机处理，跨设备链路上只传 NetherLink 自己的命令和事件。依据：实测 PC 直连手机游戏不稳定，手机本机连接稳定。
5. **CLI 优先**：`nlk.exe` 是主力接口，按"给 AI agent 用的现代 CLI"来设计。MCP 不在第一版范围内（§4.9）。
6. **调用短，关联长**：AI 对 `nlk` 的每次调用都是有时限的短进程；PC 与手机的关联由 daemon 长期持有，手机主动拨入（§4.1、§4.7）。
7. **人工只出现在一次性准备里**：首次连接由 AI 发起，人只在手机上点一下确认；之后每个会话都不需要人。需要人时一律返回退出码 10 和具体步骤（§6）。
8. **两条路线**：AI 工作流路线（本文主体）与用户调试路线（§16）。后者由开发者自己操作：启动原版 dev 应用、登录开发者账号、运行已发布的 Mod，在手机端悬浮控制台看日志、执行代码。

## 3. 总体架构

```text
PC（Windows / MSVC）
┌───────────────────────────────────────────────────────────────┐
│ Claude Code / Codex / 终端 / CI 脚本                            │
│     │ 普通进程调用：参数 + stdout JSON + 退出码                  │
│ nlk.exe（每次调用都是有时限的短进程）                            │
│     │ 命名管道 \\.\pipe\netherlink-<用户>（只允许当前用户访问）   │
│ nlk daemon（常驻，按需自动拉起；有配对设备时不退出）            │
│   ├─ 配对窗口（桌面弹窗：确认码、二维码）                         │
│   ├─ 设备链路（长连接）：发现、重连、续接                         │
│   ├─ 设备状态机（由手机推送的事件维护）、日志镜像                 │
│   ├─ SyncEngine、截图落盘、操作表（request_id → 结果）           │
│   └─ Link: Mux ◄ Secure(Noise) ◄ Transport                     │
└──────────────────────────┬────────────────────────────────────┘
                           │ 局域网 TCP（v1），设备主动拨号；未来可换中转
┌──────────────────────────▼────────────────────────────────────┐
│ Android：NetherLink App                                         │
│  :agent  前台服务（可选自启）libnetherlink_agent.so（C++20）     │
│    ├─ 就绪条件上报（§7）                                         │
│    ├─ Link（与 PC 同一份代码）                                   │
│    ├─ GameBridge：MCDevLink Safaia ＋ 执行通道（§8），只在本机    │
│    ├─ 日志环形缓冲（带序号，供断线续传）                          │
│    └─ 文件仓库与快照、logcat、进程退出证据                         │
│  :game   加载 dev libmc.so；PixelCopy；生命周期                   │
└───────────────────────────────────────────────────────────────┘
```

**为什么要有常驻 daemon：调用短，关联长。** AI 对 `nlk` 的每次调用都是一个有时限的短进程，但 PC 与手机的关联必须一直在线：手机要能随时拨入，游戏状态和日志要持续推送和记录，断线要能续接。做法和 `adb server`、`docker` 一样：`nlk` 发现 daemon 不在时自动在后台拉起，然后把命令交给 daemon 执行。用户和 agent 都不需要手动管理它。详见 §4.7。

## 4. CLI 设计（主力接口）

### 4.1 原则：调用短，关联长

- **AI 的每次调用都是短的**：`nlk` 是一次性进程，阻塞有上限，输出一个 JSON 就退出。agent 的 shell 工具本来就是这么用命令的。
- **PC 和手机的关联是长的**：由 daemon 持有，一直在线（§4.7）。手机侧的事件（游戏阶段、日志）持续推到 daemon，`nlk` 读的是 daemon 已经知道的状态。
- **目标体感对齐 MCDK**：MCDK 由 AI 自己拉起游戏进程，进程天然在 AI 手里。这里用长连接代替"进程在手里"：只要关联在线，`nlk launch` 对 AI 来说就等同于 `mcdk run`，之后的 `exec`、`logs`、`reload` 都不需要人。
- **人工只出现在一次性准备里**（§6.1）。首次连接也由 AI 发起，人只在手机上点一下（§6.2）。会话中遇到只有人能解决的情况，一律返回退出码 10 和具体步骤，不会静默卡住。

### 4.2 面向 agent 的约定

| 约定 | 内容 |
| --- | --- |
| 输出 | stdout **只输出一个 JSON 对象**。stdout 不是终端时（agent 的 shell 都是这样）自动使用 JSON；在终端里显示给人看的格式，`--json` 强制 JSON。给人看的提示一律写到 stderr。不提供流式输出 |
| 时限 | 每个命令都阻塞到完成或超时，所有等待都可以用 `--timeout` 调整。**默认超时不超过 90 秒**（Claude Code 的 Bash 默认 120 秒超时）。等待类命令超时不代表操作失败：返回当前状态和接着等的命令（`error.then`） |
| 等待 | `nlk wait` 和各命令的 `--wait` 由 daemon 收到的事件驱动，不轮询。`world_epoch` 每进入一次世界加一，`--after <epoch>` 用来确认重载后已重新进入 |
| 幂等 | 有副作用的命令可以传 `--request-id`。agent 的工具超时可能先杀掉 `nlk`，但 daemon 会把请求做完并记入操作表；用同一个 ID 重试时返回原结果，不会重复执行 |
| 日志 | 按序号游标增量读取：`--since N`，结果给出下一次用的 `next`。`--wait-for <正则>` 在时限内等到匹配就返回，可以直接当测试断言；不给 `--since` 时只看命令开始之后的行 |
| 通用调用 | `nlk call <方法>` 直接调用 agent 的 RPC 方法。帮助和参数校验由 agent 公布的方法定义生成；方法名或参数名写错时，在发出之前就报用法错误，并给出最接近的名字 |
| 代码输入 | `exec` 首推 `-f <文件>`，避免在 PowerShell 里转义 Python；其次是 `-`（读 stdin）；`-c` 只用于单行 |
| 大数据 | 截图、完整日志、同步报告、`call --output` 写成文件，JSON 里只给路径。agent 用自己的文件工具去读 |
| 用户介入 | 退出码 10，`error.user_steps` 列出人要做的每一步，`error.then` 给出人做完后继续的命令。agent 把步骤转告用户，然后执行 `then`，不自行重试 |
| 退出码 | 固定含义（§4.6），agent 可以只看退出码做分支判断 |
| 非交互 | 不弹出任何提示，不读取 stdin（除非显式传 `-`） |
| 自描述 | `nlk guide` 输出给 agent 看的使用说明；`nlk schema` 输出命令、参数和输出结构的机器可读描述 |
| 上下文 | 像 git 一样，从当前目录向上查找 `.netherlink/` 确定项目；设备用 `-d <名称或ID>` 选择，只有一台在线时可以省略 |

### 4.3 命令

| 命令 | 作用 | 关键参数 |
| --- | --- | --- |
| `nlk pair` | 开始配对：广播配对请求，立即返回退出码 10，`user_steps` 中带确认码（§6.2）。需要设备的命令在没有已配对设备时也会自动走这一步 | `--usb`（经 adb 把配对请求发到手机，用户在手机上确认；同时打开 USB 路线）、`--serial`、`--name`、`--qr <png>`（备用路径） |
| `nlk usb [on\|off]` | 可选的 USB 路线（§6.4）：on 之后 daemon 用 adb reverse 让插着线的手机走数据线；off 撤掉 reverse；默认显示状态 | |
| `nlk devices` | 已配对设备、在线状态、链路质量、就绪条件 | `remove <设备>` |
| `nlk doctor` | 逐项检查就绪条件（§7），一次性报出所有缺项和对应的 `user_steps` | `-d` |
| `nlk launch` | 唤起游戏并进入世界；没给 `--world` 且找到 `.mcdev.json` 时按工程配置先同步再进入（见下方"MCDevTool 工程"） | `--project`、`--config`、`--set`、`--no-sync`、`--world`、`--reuse`（已在同一世界时直接返回）、`--wait process\|world\|none`（默认 world）、`--timeout`（默认 90）、`--fresh`（先删除存档数据，按存档设置重新生成；游戏正在这个存档里时先结束游戏） |
| `nlk wait` | 等到某个状态：`device`（有设备在线）、`process`、`world`、`exited` | `--session <id>`、`--after <epoch>`、`--timeout` |
| `nlk status` | 设备、链路、游戏阶段、`world_epoch`、时间线、就绪条件。只读 daemon 的状态，不往手机发请求 | |
| `nlk stop` | 结束游戏并等到退出（目前直接结束进程；保存退出随 M2 加入） | `--timeout` |
| `nlk exec` | 在客户端或服务端执行 Python，结果分开给出 `value`、`stdout`、`exception` | `--side client\|server`、`-f <文件>` / `-` / `-c <代码>`、`--timeout` |
| `nlk call <方法>` | 通用入口，直接调用 agent 的 RPC 方法 | `--args <JSON>`、`--args-file`、`--output`、`--timeout` |
| `nlk logs` | 按游标读取日志；超过 50 行或 8 KiB 自动落盘 | `--since`、`--limit`、`--grep` / `--regex`、`--exclude`、`--mode auto/inline/file`、`--wait-for <正则>`、`--timeout` |
| `nlk shot` | 截取游戏画面保存到 PC 上的文件，`data.path` 是文件路径；同时返回原始画面尺寸与区域对应的像素矩形，便于把图上位置换算回全屏 | `--max-edge`（长边上限，默认 960，只缩不放）或 `--scale`（二选一）、`--region 左,上,宽,高`（占画面的比例，先按原始分辨率裁剪再缩放）、`-o`（默认当前目录下 `.netherlink/shots/shot-<时间>.<格式>`）、`--format png\|jpg`、`--quality`、`--timeout` |
| `nlk reload` | `python`：热更已加载、源文件改过的模块（逐个给出结果，有失败时退出码 6）；`addons` / `world`：重载资源与存档，等到重新进入世界才返回新的 `world_epoch` | `python\|addons\|world`、`--module <名>`（可重复，只用于 python）、`--timeout` |
| `nlk sync [dir...]` | 增量同步 Mod（只传有变化的文件），作为某个存档启用的包；再按变更类型重载：只改了行为包里的 `.py` → 精确热更这些模块；其他变化 → 重进存档；游戏不在这个存档里时只同步 | `dir`：一个或多个目录，每个是一个包或一个放包的目录（不给时用 `.mcdev.json` 的 `included_mod_dirs`，没有工程配置时为当前目录；多个目录里有相同 uuid 的包时报错）、`--project`、`--config`、`--set`、`--world`（默认游戏所在的存档，游戏没运行时为 `netherlink_test`）、`--reload auto\|none\|python\|addons\|world`、`--codec zstd\|none`（默认 zstd）、`--dry-run`、`--timeout` |
| `nlk world` | 手机上的存档：`list`、`create <id>`、`remove <id>`、`reset <id>`。每个存档有自己的设置和启用的包，可以用不同存档跑不同 Mod 的测试 | `create` 的 `--name`、`--seed`、`--type flat\|infinite\|old`、`--mode creative\|survival\|adventure`、`--difficulty`、`--cheats`、`--keep-inventory`、`--daylight-cycle`、`--weather-cycle`、`--mob-spawn` |
| `nlk test` | 在游戏里执行测试代码，收集 `[NL_TEST] {"case":..,"ok":..}` 结果行，直到 `{"done":true}`；全部通过退出码 0，有失败 6，没等到结束 5 | `<文件>` / `-` / `-c`、`--side`（默认 server）、`--repeat`（汇总并标出不稳定）、`--until <正则>`（代替 done 行）、`--timeout`（默认 60） |
| `nlk daemon` | `start\|stop\|status`，一般不需要手动调用 | |
| `nlk guide` / `schema` / `help` / `version` | 自描述 | |

### 4.4 典型流程

```powershell
nlk launch --reuse                       # 已配对时直接启动；未配对时退出码 10，按 user_steps 请用户点一下
nlk logs --limit 1                       # 记下游标 next=N
nlk sync .\mods\MyMod
nlk exec --side server -f tests\spawn_case.py
nlk logs --since N --wait-for "\[NL_TEST\] (PASS|FAIL)" --timeout 30
nlk reload world                         # 返回 world_epoch，例如 3
nlk wait world --after 3
nlk shot -o .netherlink\tmp\after.png --scale 0.5
```

与 MCDK 的对应关系：

| MCDK | nlk | 差别 |
| --- | --- | --- |
| `run --detach --reuse` | `launch --reuse` | 不需要 `--detach`：游戏本来就在手机上，`nlk` 等到目标状态或超时即返回 |
| `wait --state ready --after N` | `wait world --after <epoch>` | 由事件驱动 |
| `logs --since N --wait-for RE` | 相同 | 日志由 daemon 持续镜像，读的是本地数据 |
| `call <工具> --args` | `call <方法> --args` | 方法定义由手机上的 agent 公布 |
| `ps` | `status` / `devices` | 多一层设备 |
| `stop` | `stop` | |
| `run`（读 `.mcdev.json`） | `launch`（同一份 `.mcdev.json`） | 先把 `included_mod_dirs` 同步到手机，再按配置进入存档 |

**MCDevTool 工程**（`host/mcdev_project.hpp`）：开发主力仍在 PC 上，工程里通常已经有 `.mcdev.json`，`nlk launch` / `nlk sync` 直接读它，行为与 `mcdk run` 一致：

- 查找：`--config <文件>`（相对当前目录）> `--project <目录>/.mcdev.json` > 当前目录的 `.mcdev.json`。允许注释。显式给了却找不到时报错；`launch` 给了 `--world` 时不读工程。
- 覆盖：`--set 键=值`（可重复，点号表示嵌套键，值按 JSON 解析、失败时当字符串）。
- `included_mod_dirs`（字符串或 `{path, enabled}`，默认 `["./"]`，相对工程目录）→ 同步目录；每个目录自己是包（有 `manifest.json`）就用它，否则用它的直接子目录里的包，与 MCDevTool 一致。
- `world_folder_name`（默认 `MC_DEV_WORLD`）→ 存档 id；`world_name`、`world_type`（0 旧版 / 1 无限 / 2 平坦）、`game_mode`（0 生存 / 1 创造 / 2 冒险）、`world_seed`（null 随机）、
  `enable_cheats`、`keep_inventory`、`do_weather_cycle`、`do_daylight_cycle` → 存档设置（agent `world.configure`：有则更新、无则创建，不动已启用的包）。
  规则类设置在**每次**进入存档时写入（`set_world_info` 只改给出的字段），种子和类型只在生成时生效——与 mcdk 每次启动改写 level.dat 一致。
- `reset_world` → `launch` 时重新生成存档（`--reuse` 且游戏已在这个存档里时不重置）。
- PC 专用的键（游戏路径、调试器、日志、插件、`auto_hot_reload_mods` 等）列在结果的 `ignored` 里；地图工程（`world_source_path`）、实验玩法、`auto_join_game: false`
  列在 `unsupported` 里，不报错；不认识的键列在 `unknown` 里。

### 4.5 JSON 输出格式

```json
{"ok": true, "command": "exec", "data": {"...": "..."}, "device": "a1b2c3", "session": "s-20261216-01", "elapsed_ms": 412}
```

```json
{"ok": false, "command": "launch",
 "error": {"code": "needs_user_action", "message": "No paired phone",
           "user_steps": ["在手机上打开 NetherLink", "在“可连接的电脑”中点 DESKTOP-01（确认码 4821）"],
           "then": "nlk wait device --timeout 120",
           "retryable": false, "needs_user_action": true},
 "elapsed_ms": 35}
```

```json
{"ok": false, "command": "launch",
 "data": {"state": "loading_world", "world_epoch": 2},
 "error": {"code": "timeout", "message": "The world is still loading", "then": "nlk wait world --after 2", "retryable": true},
 "elapsed_ms": 90012}
```

`nlk exec` 要把**基础设施失败**和**用户代码抛出异常**分开：链路断开、游戏没运行属于前者；代码抛出异常时外层仍是 `ok:true`，结果在 `data.exception` 中（附带 traceback），退出码为 6。

### 4.6 退出码

| 码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1 | 其他错误 |
| 2 | 用法错误（命令、参数、方法名或方法参数写错） |
| 3 | 设备不在线或链路不可用 |
| 4 | 游戏未运行或状态不满足 |
| 5 | 超时（包括 `--wait-for` 没有等到匹配）；`error.then` 给出接着等的命令 |
| 6 | 执行的 Python 抛出异常 |
| 10 | 需要用户介入（未配对、手机端未运行、就绪条件缺失等），按 `user_steps` 转告用户后执行 `then`，不要自行重试 |

### 4.7 daemon：长连接在 PC 侧的持有者

- **持有**：
  - `DeviceHub`（设备拨入的长连接）；
  - 每台设备的状态机：在线情况、游戏阶段、`world_epoch`、就绪条件。由手机推送的事件维护，所以 `status` 和 `wait` 不需要往手机跑来回；
  - 日志镜像：持续写入 `%LOCALAPPDATA%\NetherLink\devices\<设备ID>\sessions\<会话ID>\`，没有 `nlk` 在运行时也照常记录；
  - 操作表（`request_id` → 结果）；
  - 配对窗口与信标（§6）。
- **生命周期**：
  - `nlk` 发现 daemon 不在时自动在后台拉起；CLI 与 daemon 版本不一致时，旧 daemon 退出，由新版本重新拉起。
  - **有已配对设备时不因空闲退出**，长连接一直在线；没有已配对设备、且 30 分钟没有调用时才退出。`nlk daemon stop` 显式结束。
  - daemon 被重新拉起后，需要设备的命令最多等 15 秒让设备重新拨入（手机端重连退避上限为 10 秒），超时返回退出码 3。
- **与 `nlk` 之间（已实现）**：`127.0.0.1` 上的 TCP 短连接，每次 `nlk` 调用一问一答；帧格式与设备链路的 control 层相同（`u32 BE 长度 + JSON`）。
  端口和一个随机令牌写在 `<状态目录>\daemon.json`（用户私有目录），每个请求都要带令牌，只接受回环地址。原计划的命名管道（ACL 限当前用户）与此等价，留待需要时替换。
  - 方法：`daemon.status`、`daemon.stop`、`devices`、`device.state`、`device.call`（转发给手机上的 agent）、`device.wait`、`logs.wait`、`pair.open`、`pair.wait`、`pair.cancel`。
  - `device.wait` 由手机推送的 `agent.state` 驱动，不轮询；等进程或世界时游戏退出，立即以 `game_not_running` 失败并带上退出原因。超时与失败都带回当前状态。
  - `logs.wait` 在 daemon 内每 300 ms 增量读一次手机的日志缓冲，按 ECMAScript 正则匹配。日志尚未落盘镜像（M2）。
  - **自动拉起**：只有 `nlk` 本身会拉起 daemon（`nlk daemon run`，不继承任何句柄，并尝试脱离调用方的作业）。
    调用方的作业（含嵌套作业）不允许完全脱离时，daemon 可能随作业一起结束，下一条命令再重新拉起；手机的重连退避保证它很快重新拨入。但首次配对与 `nlk daemon start` 需要窗口/进程在命令退出后继续存活：此时避免弹出即关的配对窗口，改为返回 `daemon_unavailable`，引导先常驻运行 `nlk daemon run` 或改用 `nlk pair --wait` 在前台保持配对窗口直到配对并确认凭据送达完成。
  - 状态目录：`NLK_HOME`，否则 `%LOCALAPPDATA%\NetherLink`；已配对设备的长期凭据在 `trusted.json`。设备监听端点可用 `NLK_LISTEN` 改。
- **并发**：支持多个 agent 同时调用。同一设备的会话类操作（`launch`、`stop`、`sync`、`reload`）串行执行，`exec`、`call`、`logs`、`shot` 可以并发。
- daemon 的启动、退出和错误写入 `%LOCALAPPDATA%\NetherLink\daemon.log`，`nlk doctor` 会读取它。

### 4.8 给 agent 的说明

仓库提供 `docs/agents.md`，`nlk guide` 输出相同内容。可以直接放进项目的 `CLAUDE.md` / `AGENTS.md`，也可以做成 skill。内容只讲工作流和约定（§4.2），不重复命令参数，参数以 `nlk schema` 为准。

### 4.9 关于 MCP

第一版不做。CLI 已经覆盖全部能力，而且 agent 可以直接组合命令、用文件工具读结果、在 shell 里写循环。如果以后确实需要 MCP，就写一个很薄的适配层，把 `nlk schema` 里的命令一对一映射成 tool，不在 MCP 里实现任何逻辑。

## 5. 链路

```text
L4 服务层   control(JSON-RPC：game.* / device.* / files.*) │ logs 事件流 │ capture │ bulk
L3 多路复用  channel id 分帧、按通道的信用窗口流控、优先级：control > exec > logs > bulk
L2 安全会话  Noise_XX_25519_ChaChaPoly_BLAKE2b（Monocypher），静态公钥在配对时互相固定
L1 传输      ITransport：TcpTransport（v1） │ RelayTransport（预留，§11）
```

- L3 帧格式：`[u32 len][u8 type][u32 channel][payload]`，type 为 `OPEN / DATA / WINDOW / CLOSE / PING`。
  - 数据通道（已实现，用于 Mod 上传）：打开方分配通道号（设备奇数、PC 偶数），`OPEN` 携带 JSON 元数据，对方不接受时回 `CLOSE{code,message}`。
  - 流控：每个方向初始 2 MiB 信用，接收方把数据交给处理函数后立即用 `WINDOW` 归还，所以接收方写盘慢时发送方自然停下；大文件同步不会阻塞执行和日志。
    （256 KiB 时实测在模拟器上只有约 2.4 MB/s，2 MiB 时约 5.3 MB/s。）
  - 关闭是半关闭：双方各发一次 `CLOSE`，上传时发送方发完即关，接收方处理完再关并带上结果；会话断开时未关闭的通道以断开原因结束。
- control 通道的一条 RPC 消息就是一个 mux 帧，最多 1 MiB。回复超过上限发不出去时，回复方改回 `frame_too_large` 错误，请求方立即失败，不会一直等到超时；可能很大的结果要分页（如 `sync.manifest`）或走数据通道。
- 链路心跳间隔 5 秒，15 秒无响应才判定断开（容忍 Wi‑Fi 省电造成的延迟尖峰）。断开后指数退避重连，并按会话 ID 续接。
- **握手**：设备拨入后，第一条消息是设备发出的请求 `link.hello{protocol, token, device{id,name}, agent_version}`，PC 回复 `{protocol, pc{id,name}}`。令牌不符时返回 `device_not_paired`，设备停止重试；协议版本不符时返回 `protocol_error`。Noise 落地后，握手改在加密会话内进行，消息格式不变。
- **已实现（M1 第 2 步，见 spike-results #11）**：
  - L1 TCP、L3 mux（control 通道与数据通道）、L4 对称 JSON-RPC（`RpcPeer`）、握手；
  - 设备侧 `PcLink`（指数退避重连）；
  - PC 侧 `DeviceHub`（按设备 ID 登记，同一 ID 的新连接替换旧连接）。
  - 尚未实现：L2 Noise 与配对，这一步先用过渡令牌；通道优先级；按会话 ID 续接。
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
    virtual Result<Endpoint> listen(const Endpoint&, StreamHandler) = 0; // PC 局域网侧，返回实际端点
};

// 按 URI scheme 注册；未注册的 scheme 返回 transport_not_available，不会悄悄改用其他方式
class TransportRegistry;

}
```

## 6. 首次连接、配对与发现

MCDK 由 AI 自己拉起游戏进程，没有"连接"这一步；安卓上第一次建立信任必须有人参与。设计目标是**人工只发生一次、只在手机上点一下，并且由 AI 发起**，之后每个会话都不需要人。

### 6.1 人工动作只放在一次性准备里

| 档 | 频率 | 内容 |
| --- | --- | --- |
| 一次性 | 每台手机、每台电脑各一次 | 安装 NetherLink App 并打开；确认 dev 版（§7）；配对：在手机上点一下（§6.2）；授予"显示在其他应用上层"（后台启动游戏）及电池优化豁免；PC 首次监听时允许 Windows 防火墙（专用网络） |
| 环境 | 测试机摆好后通常不再变 | 插电；开发者选项中打开"充电时保持唤醒"；测试机不设锁屏；与 PC 在同一个局域网 |
| 每次会话 | 通常为 0 | 手机重启后默认打开一次 App，可选开启「开机自动连接电脑」；PC 重启后由 `nlk` 自动拉起 daemon；游戏的启动、重启、退出由 AI 完成 |

手机首次打开 App 时用向导确认 dev 版、后台权限、电池设置和配对。开机自动连接仅在设置页提供，不属于就绪条件（§7），也不阻塞配对。

### 6.2 首次连接由 AI 发起

```text
AI   nlk launch（或 nlk pair）
     → 没有已配对设备：自动拉起 daemon，打开配对窗口（5 分钟），
       在每张网卡上广播配对信标，PC 桌面弹出配对窗口；
       nlk 立即返回退出码 10：
       user_steps = ["在手机上打开 NetherLink",
                     "在“可连接的电脑”中点 DESKTOP-01（确认码 4821，与电脑上弹出的窗口一致）"]
       then       = "nlk wait device --timeout 120"
AI → 人  转述两步
人   打开 App，点确认码一致的那台电脑
     → 手机拨号，Noise XX 握手，双方固定对方公钥，配对窗口关闭
AI   nlk wait device → 返回已配对设备的名称和型号
AI   nlk launch      → 之后与 MCDK 的体感一致
```

- **配对信标**：`{pc_id, pc_name, pc_pk, port, addrs, nonce}`，配对窗口内每秒发送一次。确认码由 `pc_pk` 和 `nonce` 派生（4 位），手机在 PC 名称旁显示同一个码。人点的是确认码一致的那一项，所以局域网里伪造的 PC 会被认出来；随后的 Noise XX 握手验证 PC 确实持有 `pc_pk` 对应的私钥，冒名者无法完成握手。
- **手机端**：配对页在前台时持有 `MulticastLock` 接收广播；点击后向信标中的地址并发拨号（§6.3）。
- **PC 端的防护**：一个配对窗口只接受一台设备，配对完成后立即关闭；`nlk wait device` 返回设备名称和型号，由 AI 转告用户；配错了可以用 `nlk devices remove` 撤销。剩余风险是同一局域网里有人恰好在这几分钟内抢先配对，在开发工具的使用场景下可以接受，并在文档中写明。
- **备用路径：扫码**（手机收不到广播时使用，例如 AP 隔离或路由器过滤广播）：
  - 配对 URI：`netherlink://pair?v=1&pk=<PC公钥b32>&ep=nl+tcp://192.168.1.10:47100&ot=<一次性令牌>`。`ep` 可以出现多次，**未来的中转地址也写在这里**。手机连上后先完成 Noise XX，再出示 `ot`。因为令牌只出现在二维码里，这条路径连"抢先配对"也能防住。
  - **二维码怎么展示给人**：`nlk` 的输出只给 AI 看，所以由 daemon 在 PC 桌面上弹出**配对窗口**。daemon 是 `nlk` 从用户的桌面会话拉起的，可以直接创建窗口。
    - 实现：Win32 + GDI 画一个置顶的小窗口，不引入 UI 框架；二维码编码用单文件库（nayuki qrcodegen，MIT）。
    - 内容：电脑名与地址、二维码、6 位配对码、剩余时间、取消按钮（已实现：Win32 + Direct2D，`src/host/ui`）。
    - 配对成功、超时或取消时自动关闭。
    - 主路径也会弹出这个窗口：人在电脑屏幕上就能看到确认码，不依赖 AI 转述。
  - 没有可用桌面时（SSH、CI、服务会话），不弹窗，改为写出 PNG；`user_steps` 中给出 PNG 路径和配对 URI。`nlk pair --qr <png>` 可以显式指定输出位置。
  - **手机怎么扫**：
    - **主要方式是 App 内的扫码**（已实现）：主页顶栏常驻扫码图标；未连接时主按钮就是"扫码连接"；连接页最上方是扫码卡片，手动填写折叠在下面。相机用 Camera2，打开扫码页时才申请权限，不引入 AndroidX。
    - 解码用 zxing-core，但**不进入主 APK 的 classes.dex**：dev 版自带 zxing，而游戏类加载器优先加载宿主的类，宿主若带 zxing 会替换掉 dev 版自己的版本。zxing 与一个很薄的包装（`android/scanner`）单独编译成 `assets/scanner/classes.dex`，只在主进程打开扫码页时加载；
    - App 同时注册 `netherlink://pair` 深链接，作为补充。实测（2026-12-16，荣耀）：系统扫码能正确识别二维码内容，但把 `netherlink://` 当作普通文本，只提供"搜索"，不会打开 App，所以不能依赖深链接；
- **备用路径：输入配对码**（无法扫码时使用。典型场景是用户自己的安卓模拟器：它没法用相机扫自己电脑的屏幕）：
  - 配对窗口除了二维码，还显示一个 **6 位数字配对码**，与一次性令牌 `ot` 同时有效，生命周期相同（5 分钟，配对成功即关闭）。
  - 手机连接页的"输入配对码"：一个 6 位数字框加一个电脑地址框。填满 6 位且已有地址时自动提交。在模拟器上这一项排在扫码前面，并且默认展开。
  - **地址自动查找**：并发试连 TCP 47100。先试最可能的地址：Android 模拟器试 10.0.2.2，Genymotion 试 10.0.3.2，另外试上次连接的电脑；然后扫描本机所在的 /24 私有网段（模拟器的虚拟网段不扫）。只认"连上后对方保持静默"的端口：电脑端等手机先发 hello，而模拟器的虚拟网络、代理会先替任意地址接下连接再立刻断开。找到多台时列出来供选择；找不到时照配对窗口里的地址手填，没写端口就用 47100。二维码里有多个 `ep` 时也用同样的方法选最先连通的一个。
  - **防暴力尝试**：只有形如 6 位数字的凭据才计入失败次数，连续 5 次输错就关闭配对窗口；1/10⁶ 的猜中概率乘以 5 次，在局域网和 5 分钟的窗口内足够。手机上残留的旧长期凭据（不是 6 位数字）会在后台不停重连，它被拒绝但不计数，否则会替用户把次数耗光（`link_session_tests` 中有用例）。
  - **签发长期凭据**：配对码或 `ot` 通过后，PC 在 `link.hello` 的结果里返回 `token`（32 位十六进制，随机生成），并把它加入信任列表；手机只在收到这个长期凭据后才保存连接设置（`pairPc`），之后用它自动重连，电脑重启也不需要再配对。配对码输错不会留下一份注定被拒绝的设置。
  - 现阶段是过渡实现：凭据以明文令牌在链路上出示，Noise XX 与公钥固定落地后，配对码改为在握手之后出示，长期凭据改为双方的公钥。
  - 已在模拟器上验证（2026-12-16，开发控制台 `nl_link_console --pair`）：输入配对码完成配对，电脑签发凭据，手机保存；不带 `--pair` 重启控制台后，手机用长期凭据自动连回。
- **PC 地址的排序**：配对窗口显示的地址、二维码里 `ep` 的顺序，都按"有默认网关的物理网卡（以太网 / Wi‑Fi）上的私有地址"优先；没有网关的虚拟网卡（Hyper-V、WSL）靠后；`198.18.0.0/15` 直接去掉，它是代理软件 TUN 模式常用的保留段，手机永远连不上。
- **开发期**：模拟器和开发机仍可用 adb 向 `AgentService` 发 `CONNECT_PC{endpoint, token}`（第 2 步的过渡令牌握手），只用于开发 NetherLink 本身，不是产品路径。

### 6.3 发现、重连与多网卡

- **密钥**：PC 和设备各自生成长期 X25519 密钥对。PC 私钥用 DPAPI 保护；设备私钥用 Android Keystore 包装后存在私有存储中。配对记录在 PC 侧按用户保存（`%LOCALAPPDATA%\NetherLink\`，同一台手机可以服务多个项目），在手机侧保存在 App 私有目录。
- **信标逐网卡发送**：Windows 上发往 `255.255.255.255` 的广播通常只从一张网卡出去，因此 daemon 枚举每张活动网卡，分别向各自子网的定向广播地址发送信标 `{pc_id, port, addrs}`。设备只理会已配对 PC 的信标；收不到信标时（例如 AP 隔离），按记录的端点直连。
- **候选地址并发拨号**：设备对所有候选地址同时发起连接，以最先完成 Noise 握手的为准，其余立即关闭。不靠猜测哪张网卡是"正确的"。
- **身份与地址解耦**：认证只看公钥，不看 IP。地址变化后重连属于正常续接，不需要重新配对。
- **重连**：设备断线后按指数退避重连，上限 10 秒，保证 daemon 重新拉起后很快恢复关联（§4.7）。
- **设备固定走 Wi‑Fi**：用 `Network.bindSocket` 绑定到 Wi‑Fi 网络，避免系统在 Wi‑Fi 质量差时切到蜂窝网络。有活动会话时持有 `WifiLock(WIFI_MODE_FULL_LOW_LATENCY)`。
- **Windows 防火墙**：daemon 第一次监听时，Windows 会弹出放行提示，这是 PC 侧唯一的一次人工动作（§6.1）。`nlk doctor` 检查规则是否存在，缺失时在 `user_steps` 里给出操作步骤。

### 6.4 USB 路线（可选，已实现，模拟器验证 2026-12-17）

局域网连不通（防火墙、访客网络、AP 隔离、公司网络）或想要更低延迟时，用数据线。只用 adb 的一项能力：

- **隧道**：`adb reverse tcp:47100 tcp:47100` 把手机上的 `127.0.0.1:47100` 转到电脑的 daemon。NetherLink 自己的链路（RPC、数据通道、日志、截图、Mod 同步）原样跑在里面，协议不变。
- **配对请求**（只在 `nlk pair --usb` 时）：`adb shell am start -a VIEW -n dev.netherlink/.app.LauncherActivity -d 'netherlink://pair?...&pc=<电脑名>'`。任何应用都能发这样的意图，所以 App 一律弹确认框，用户确认后才配对；首次设置没走完时，到"连接电脑"一步再弹。

实现：

- **默认关闭**。`nlk usb on` 写 `<home>/usb.json`，daemon 之后（含重启后）每 3 秒列一次 `adb devices`，给新出现的设备建 reverse，每 30 秒核对一次（adb server 重启、设备重插后 reverse 会丢）。`nlk usb off` 撤掉自己建的 reverse。不打开就不碰 adb，也不会拉起 adb server。
- **adb 来源**：用户自己的 adb（`NLK_ADB`、PATH、`ANDROID_HOME`/`ANDROID_SDK_ROOT`、Android Studio 默认位置），不随包分发，也不代为下载（platform-tools 的许可不允许再分发）。由 `nlk` 按自己当前的环境查找后传给 daemon 并记住（daemon 的环境是启动时的快照，看不到用户刚改的 PATH）；找不到时返回退出码 10，`user_steps` 指向官方下载页。子进程不弹窗、只继承输出管道（adb server 是常驻子进程，不能让它继承 daemon 的监听端口）。
- **手机端**：保存的端点列表最前面总是 `nl+tcp://127.0.0.1:<端口>`（AgentController.withUsbFirst），每一轮按顺序拨号，回环端点被拒绝（可能是别的电脑的 adb reverse）只跳过它。经局域网在线时每 5 秒试连一次回环端点，连得上就断开重连改走 USB（中断约 1 秒）；改走失败则 60 秒内不再试。
- **路线显示**：手机在 `link.hello` 里报告自己拨的端点，PC 据此给出 `route: usb | lan`（不能看来源地址：模拟器经 10.0.2.2 连进来时来源也是 127.0.0.1）。`nlk status` 显示 `(online, usb)`，手机主页显示"USB 数据线"。
- **实测**（模拟器）：USB 配对 → `route usb`；拔线（`adb reconnect` 且 reverse 已撤）→ 自动回到局域网；重新插上 → 约 10 秒内自动切回 USB；经 USB 跑完 21 项端到端回归。

## 7. 设备端：NetherLink App

| 进程 | 职责 | 语言 |
| --- | --- | --- |
| `:agent` | 前台服务（开机自启可选）；链路；GameBridge；文件仓库；本进程 logcat；`ApplicationExitInfo`；就绪条件上报 | Java 外壳 + `libnetherlink_agent.so`（C++20，大部分逻辑在这里） |
| `:game` | 读取启动配置 → `Os.setenv(NL_*)` → 加载 dev libmc.so；PixelCopy；退出证据 | Java（参考 mcpywrap 的 game-host，不做 Python 注入） |
| 主界面 | 首次向导（确认 dev 版、配对、权限）、可连接的电脑列表、扫码、待命页、就绪条件 | Java，几个页面即可 |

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
3. **版本确认**：按大版本（版本名前两段）验证，记在 `DevRuntime.VERIFIED_SERIES`（当前 3.9、3.10；实测过 3.9.100.297020 真机、3.10.100.301421 模拟器），
   同一大版本内的小版本是补丁修复，视为已验证。其他大版本不拒绝——引擎接口在版本之间通常不变——
   向导里标为"未验证"，写明已验证的大版本和可能的兼容问题，由用户确认后使用。确认记录绑定 versionCode 与签名，任一变化都需要重新确认。
   唯一的硬条件是引擎库 `libminecraftpe.so`（arm64）存在，缺失时为 `runtime_engine_missing`。`runtime` 状态里有 `verified`、`verified_versions`、`usable`。
4. **代码（已实现，`android/`）**：`AppComponentFactory` 拦截 Manifest 中声明的 `com.mojang.minecraftpe.MainActivity`，构造游戏类加载器 `DexClassLoader([NetherLink base.apk, dev base.apk(+splits)], 父 = 平台加载器)`，实例化 **`NlGameActivity extends com.mojang.minecraftpe.MainActivity`**。这个薄子类只负责资源、`getClassLoader` 和生命周期证据，其余全部沿用 dev 版自己的实现。
   - 与 mcpywrap 的区别：mcpywrap 用 903 行的类**整体替换** `MainActivity`，并给几百个 native 回调写桩；薄子类只覆盖几个方法，对版本变化不敏感得多。
   - 依据：dex 分析显示 dev 版 `MainActivity` 是 public、继承 `GameActivity`、`onCreate` 为 public，且没有 final 方法。
   - 我们的 APK 不带 AndroidX，避免和 dev 版自带的 AndroidX 同名冲突。
5. **资源**：`NlGameActivity.attachBaseContext` 用 `ResourcesLoader`（API 30+）加载 dev 版 APK 的资源。
6. **原生库**：游戏类加载器的库搜索路径为 dev 版的 `nativeLibraryDir`。dev 版 `MainActivity` 的静态初始化会自己 `System.loadLibrary`（`c++_shared`、`HttpClient.Android`、`PlayFabMultiplayer`、`fmod`、`minecraftpe`）。每次启动都在全新的 `:game` 进程中进行，因为同一进程里引擎库不能被第二个类加载器再加载一次。
7. **跳过网易 SDK、离线进世界（已在模拟器上验证）**：dev 版每次启动都要接受用户协议并登录网易账号，不适合自动化。薄子类覆盖 `unisdkInit()`（不初始化 SDK），覆盖 `setRuntimeMsg()` 识别 `engineIsReady`，覆盖 `tick()` 驱动 `OfflineLauncher`：经 dev 版引擎导出的 `nativeJsCall`（Python 桥，由 `libnetherlink_game.so` 在游戏类加载器的 namespace 内 `dlsym` 取得）执行 `InitOfflinePlayer` + `set_offline_start` + `play_world`。Safaia 在这种模式下照常工作。
8. **离线兼容：通用设置（Mod 设置界面，2026-12-17 模拟器验证）**：`Minecraft/GeneralSetting` 在 dev 版默认走 cocos 实现，靠登录后云端下发的 itemId 区分 Mod，界面是网易大厅的资源窗口；离线没有登录，`RegisterSettingInst` 返回 None、`OpenSettingUI` 打不开。游戏内运行时（`nl_runtime.py`）在类上打补丁，让这个系统走引擎自带的非 cocos 实现：按 Mod 的 `modNamespace` 分页，`OpenSettingUI` 打开 Python 版 `SettingScreen`。不伪造 itemId（否则所有 Mod 挤进同一个设置实例），也不改全局的 `B_COCOS_ENABLED`。只影响 AI 路线的离线启动，用户调试路线（原版 dev 应用、已登录）不受影响。
8. **宿主 Manifest 与 dev 版对齐**：targetSdk 28；按 dev 版原名声明 SDK 会校验的组件（`PushService` 等，实例化为空实现）、FileProvider、不含凭据的 application meta-data。细节见 spike-results #8。
9. **首次使用时向用户确认**：显示检测到的包名、版本和签名证书摘要，用户确认后记录下来。之后签名或版本变化时需要重新确认。这里的"授权"是指这一步用户确认，不是 Android 运行时权限。

dev 版更新后路径会变，所以每次启动都重新解析，不缓存绝对路径。不复制 2 GiB 资源，也不需要存储权限。

### 游戏的生命周期只由 AI 控制

和 MCDK 一样，游戏只在 AI 需要时运行：

- **打开 App 不会自动启动游戏。** 待命页只启动 agent、显示状态；从最近任务恢复、进程回收后重建、旋转屏幕都不会重放任何启动意图。
- **启动和关闭都由 AI 发起**：`nlk launch` / `nlk stop`（经 agent 的 `game.launch` / `game.stop`）。agent 不会在游戏退出或崩溃后自动重启它，只把退出证据报给 PC。
- 待命页上的"启动游戏"按钮只用于手动排查，不是常规路径。

**屏幕方向**：App 自己的界面固定竖屏，并自行处理配置变化，旋转时不重建；游戏 Activity 固定横屏（`sensorLandscape`）。启动游戏时切到横屏，游戏退出后回到竖屏的待命页。

**正式界面（已实现首版）**：首次向导（确认 dev 版 → 后台运行权限 → 连接电脑）、主页（电脑、游戏、就绪条件三张卡片，状态实时推送）、诊断信息（会话时间线、后台服务细节、复制完整状态）。只用平台控件（不引入 AndroidX），Android 12+ 使用系统动态取色，支持深色模式。可连接的电脑列表与扫码随配对（M1 第 3 步）加入；在此之前连接电脑用手动填写地址与连接码。

### 进程生命周期与保活（已实现，见 spike-results #12）

不变量：**游戏绝不会在没有 agent 的情况下运行**。

| 机制 | 内容 |
| --- | --- |
| 游戏绑定 agent | `:game` 以 `BIND_AUTO_CREATE \| BIND_IMPORTANT` 绑定 `AgentService`：游戏在前台时 agent 获得同等的进程优先级 |
| agent 崩溃后恢复 | 游戏发现断开后立即把 agent 拉起来（不等系统的重启退避），重新登记会话（`attachGame`），拿到新的运行时接入点；游戏内运行时经 `_netherlink.retarget` 改连，会话不中断 |
| 兜底 | agent 20 秒内没有回来：游戏记录 `agent_lost` 证据后自行退出 |
| 游戏退出检测 | agent 监听游戏 binder 的死亡通知，立即记录退出，并读取系统的退出原因（`ApplicationExitInfo`：crash、signaled、low_memory……） |
| agent 重启恢复会话 | 会话（含时间线）持久化；agent 重启时若游戏进程已不在，立即判定结束，否则等待游戏重新登记 |
| 常驻 | 前台服务 + 常驻通知（显示电脑与游戏状态，游戏运行时带“停止游戏”）、`START_STICKY`。`BootReceiver` 默认禁用，用户主动开启且已有配对时才在开机或更新后拉起服务 |
| 锁 | 游戏运行期间持有 CPU 唤醒锁；配置了电脑链路时持有 Wi‑Fi 低延迟锁 |

主界面、`:game` 与 agent 之间经 AIDL（`IAgentService` / `IAgentListener` / `IGameClient`）通信，状态以 agent 为准，主界面只展示和转发操作。

### 后台与息屏

游戏只有在手机真实屏幕上可见时才运行：息屏或切到其他应用后，渲染表面被系统回收，引擎暂停，游戏内运行时随之停止。曾验证把游戏放到 agent 自建的离屏虚拟屏上运行，但普通应用没有在虚拟屏上启动 Activity 的权限（spike-results #13），此路不通。只调暗屏幕不能防止 OLED 烧屏，也不采用。后续方案待定（见 §12）。

### 就绪条件：保证 AI 随时能拉起游戏

没有 ADB 之后，最主要的难点是：Android 10+ 禁止 App 从后台启动界面；厂商系统还会清理后台、限制自启动。下面这些条件全部满足时，AI 才能像在 MCDK 里一样随时启动游戏。

agent 在连上 PC 时上报一次每一项的状态，之后状态变化时再推送。`nlk status`、`nlk devices` 和 `nlk doctor` 都会显示这些状态。`nlk launch` 会先检查，缺项时返回退出码 10，`user_steps` 中只列出缺少的那几项。

| 条件 | 为什么需要 | 怎么判断 | 缺少时请用户做什么 |
| --- | --- | --- | --- |
| agent 在运行 | 长连接的手机端 | 设备是否在线（daemon 直接知道） | 打开 NetherLink |
| 电池优化豁免 | 防止后台被杀、网络被限制 | `PowerManager.isIgnoringBatteryOptimizations` | 在设置中把 NetherLink 设为"不优化"（App 内直接跳转） |
| 后台启动游戏 | AI 随时拉起游戏 | `Settings.canDrawOverlays`，或待命页正在前台；同时检查小米 AppOp 10021 这类厂商限制 | 授予"显示在其他应用上层" |
| 屏幕可用 | 游戏只在可见时渲染和 tick | `PowerManager.isInteractive`、`KeyguardManager.isKeyguardLocked` | 解锁手机；建议关闭锁屏，并打开"充电时保持唤醒" |
| dev 版已确认 | 版本确认（见上文"加载方式"第 3 条） | 确认记录与当前版本、签名一致 | 在 App 中确认 dev 版 |

补充：

1. **待命页**：没有悬浮窗权限时，待命页保持前台并常亮，此时启动 `:game` 属于前台启动；游戏退出后回到待命页。授予权限后不依赖待命页。
2. **锁屏**：游戏 Activity 设置 `setShowWhenLocked` 和 `setTurnScreenOn`，agent 持有唤醒锁。锁屏时能否正常显示需要逐个厂商实测（§12 第 4 项），所以推荐的环境仍然是不设锁屏。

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
| 重载 | `game.reload`，由 `nlk sync` 根据变更类型自动选择（见下方"重载"） |
| 截图（已实现） | `game.shot` → agent 经 `IGameClient.capture` 让 `:game` 用 PixelCopy 抓游戏的 SurfaceView（游戏画在窗口下方的 SurfaceView 图层上，抓窗口只得到纯白），按 `region` 在原始分辨率上裁剪、再按 `max_edge` / `scale` 缩放、编码后写到 `nl/outbox`；daemon 再用 `file.fetch` 数据通道取回、核对大小与指纹后写入本机文件，手机上随即删除。不需要录屏授权；1200×540 的 PNG 约 0.1 秒 |
| 测试（已实现） | `nlk test` 记下日志游标后执行测试代码；同步结果从执行的 stdout 读，异步结果（定时器、事件回调）从日志读，直到 `[NL_TEST] {"done":true}` 或 `--until`。运行时提供 `_netherlink.test(case, ok, **info)` / `_netherlink.test_done(**info)`，写当前的 `sys.stdout`（在 `nlk exec` 的捕获中时绕过捕获），保证进入游戏日志 |
| 停止 | 请求保存退出 → 观察世界卸载 → 超时后结束 `:game`（参考 mcpywrap 的 exit_evidence） |
| 崩溃 | `ApplicationExitInfo` 的退出原因和 tombstone 摘要，写入时间线 |

**重载（已实现，模拟器验证，2026-12-16）**：
- **python**：游戏内运行时用网易自带的 `common.utils.xupdate.update(模块名)`，原地替换函数与类，已持有的引用随之更新，与 MCDevTool 的机制相同。
  - 给出 `modules` 时只更新这些。否则扫描已加载模块，源文件修改时间晚于上次重载的就更新。
  - 网易 Mod 模块的 `__file__` 是点分形式，在行为包目录下拼出 `.py`。包目录取自 `<数据目录>` 与 `<数据目录>/games/com.netease` 下的 `behavior_packs`、各存档的 `behavior_packs`，数据目录由宿主在安装运行时时传入。
  - 逐个模块捕获异常，失败的给出类型、消息与 traceback。
  - 不做 MCDevTool 那种文件监听自动热更，由 AI 显式触发；`nlk sync` 知道改了哪些文件，会按模块名精确热更。
  - 已用经 `nlk sync` 部署的真实 Mod 验证：改 `.py` 后同步，热更这一个模块约 0.4 秒，模块与热更前保存的旧引用都换成新代码；改出语法错误时逐模块报错（退出码 6），游戏继续运行旧代码。
- **addons / world**：**安卓版引擎没有 `restart_local_game`**。Python 层的同名包装存在，但原生的 `_clientlevel` 里没有这个函数，调用即抛 `AttributeError`。所以拆成三步：
  1. 运行时先回复调用方，再 `quit_local_game` 退出到主菜单。
  2. 离开世界后，重载资源时调用一次 `refresh_addons`。
  3. 再执行一次离线进世界脚本。刚离开时引擎还在收尾，`play_world` 会返回 False（没有副作用），所以每 2 秒重试，最多 60 秒。
  - 实测 `world` 约 19 秒，`addons` 约 16 秒。
- **world_epoch**：运行时每个 tick 采样，进出世界时通知 agent（`runtime.world`），重连时补发。agent 进入世界时把 `world_epoch` 加一，离开时阶段回到 `loading`。
  - "进入世界"以**加载界面关闭**为准：`level_id` 有效、且最上层界面（`extraClientApi.GetTopUI()`）不再是加载期间的 `'-1'`（变成 `in_game_play_screen` / `hud_screen`）。
    实测 `level_id` 比加载完成早 10–15 秒（模拟器上），只看它的话 `launch` / `reload world` 返回后截到的是加载界面。
    `clientlevel.check_chunks_fully_loaded(r)` 在加载界面关闭前就已为真，不能作为信号。判定为已加载后锁定到离开这个世界；取不到界面信息、或 120 秒仍未关闭时按已加载处理。
  - 加载界面关闭后画面还会淡入一两秒（模拟器上），不追求逐帧精确。
  - 装好运行时的会话只以 `runtime.world` 推进阶段；宿主的 `offline_world_entered`（`level_id` 有效时就到）只留作时间线证据，没有运行时时才用它。
  `nlk reload world` 先读当前 epoch，再等它变大，所以返回时已经确认重新进入世界。

**游戏会话状态机在原生 agent 里（2026-12-16 从 Java 下沉）**：`agent::GameSessions`（`src/agent/core/game_session.*`）负责阶段、`world_epoch`、时间线、持久化（`files/agent/session.json`，格式与原 Java 实现相同）、`launch --reuse` 判断与各种结束原因，有单元测试逐条锁定原来的行为。
Java 的 `AgentController` 只做 Android 平台相关的事：拉起与结束游戏进程、binder 死亡通知、查询游戏进程是否还在与系统退出原因、保活锁与界面推送，查好后经 `NativeAgent.session(op, args)` 交给原生侧；启动看门狗、重新登记宽限、停止兜底这些定时检查仍由 Java 按时触发。
运行时的 `runtime.world` 直接在原生侧更新会话，不再绕道 Java；会话变化时原生侧直接把状态推给 PC，并通知 Java 刷新保活锁与界面。
回归：`tools/dev/e2e_smoke.py` 在真机或模拟器上跑一遍主要命令（含"agent 进程被杀后游戏重新登记、会话继续"），重构前后各跑一次对比。

**手机 agent 提供给 PC 的方法（已实现）**：
- `agent.status`：运行时接入点与链路状态，`state` 中是应用状态（游戏会话含时间线、dev 运行时、就绪条件）。
- `game.launch {world?, world_name?, reuse?}`：由 Java 的 AgentController 处理，原生 io 线程经 JNI 交给 control 线程，完成后异步回复。dev 版未安装或未确认时返回 `needs_user_action`。
- `game.stop`、`game.exec {side, code, timeout_ms}`、`game.reload {kind: python|addons|world, modules?}`、`game.ping`。
- `sync.manifest`、`sync.delete`、`sync.commit` 与上传数据通道 `sync.upload`：Mod 同步（§10）。
- `world.list`、`world.create`、`world.remove`、`world.reset`：存档管理（§10）。
- `logs {after | tail, limit}`：读 agent 内 Safaia 的日志环形缓冲。Safaia 在 AI 路线有游戏会话期间、或悬浮控制台开启时运行。
- 应用状态变化时，手机向 PC 推送通知 `agent.state`；daemon 在设备上线时读一次 `agent.status` 补齐。

## 10. Mod 同步与存档（已实现，模拟器验证，2026-12-16）

PC 是 Mod 的唯一数据源，设备上的包可以随时丢弃并重建。由 AI 显式调用 `nlk sync`，不做文件监听。

**安卓版加载 Mod 的事实**（快速验证得到）：
- `world.play_world(level_id, name, resource_packs, behavior_packs, ...)` 的两个包参数是**包目录名**列表，对应 App 内部数据目录 `files/games/com.netease/{behavior,resource}_packs/<包名>`；存档里的 `world_behavior_packs.json` 不起作用。
- 网易的导入器（`sys.path_hooks` 里的 `redirect.McpImporter`）只加载 `.mcs`（加密的字节码），不认普通 `.py`。运行时因此在安装时向 `sys.meta_path` 加一个导入器：只在行为包目录（`sys.path` 里含 `behavior_packs` 的条目，进世界时由引擎加入）里找 `.py`，找不到交还原有机制；热更时在原模块对象上重新执行。
- 建存档：`world.create_world(level_id, generator_type, init_with_map, bonus_items, seed)`（generator_type：0 旧版有限、1 无限、2 超平坦），规则用 `world.set_world_info` 的 `basic_info`（game_type、difficulty、level_name）与 `cheat_info`（enable、keep_inventory、daylight_cycle、weather_cycle、mob_spawn）。

**包与存档**：
- 包名 = `manifest.json` 的 `header.uuid` 去掉横线、转小写（与 MCDevTool 相同），不同 Mod 的目录同名（例如都叫 `BP`）也不会冲突；同一目录里两个包 uuid 相同时报错。
- 每个存档有一份配置 `files/nl/worlds/<id>.json`：名称、创建选项、启用的包。`nlk world create` 写配置，数据在第一次进入时由引擎按配置生成；`reset` 只删数据，`remove` 连配置一起删。正在使用的存档不能删除或重置（退出码 4）。
- `nlk sync --world <id>` 把这次同步的包设为这个存档启用的全部包；同一个包可以被多个存档启用。同步过的包登记在 `files/nl/sync/packs.json`，没有任何存档再启用时删除（只删登记过的，其他来源的包不动）。
- 进世界脚本（`nl_start_world.py`，APK 资源）每次执行都重新读取存档配置，所以同步后重进存档就会带上新的包列表。

**流程**（`nlk` → daemon → 手机 agent）：
1. PC 扫描目录：目录本身有 `manifest.json` 就是一个包，否则它的直接子目录是包；包类型看 `modules[].type`（`resources` 为资源包，其余为行为包）。跳过隐藏文件、`__pycache__`、`*.pyc`。每个文件算大小与指纹（FNV-1a 64，只用于比对）。
2. `sync.manifest`：agent 返回手机上这些包的文件清单，以及目标存档当前启用的包。手机上的清单来自真实的目录列表，所以本地删掉的文件、包都能比出来。
   - 文件多时清单会超过单个 mux 帧（1 MiB），所以 `nlk` 按页取：请求带 `page_bytes`（256 KiB），agent 每页只放这么多字节的文件条目，还有剩余时返回 `next`，`nlk` 原样作为 `cursor` 取下一页。不认识分页参数的旧版 agent 一次返回全部，没有 `next`。
3. 上传：daemon 读本地文件，经一个数据通道（kind `sync.upload`）把全部变更文件作为一条流发出：一串记录 `[u32 头长度][头 JSON {type,name,path,size,hash}][内容]`，不经 base64、不逐个等回复。
   - 默认整条记录流压成一个 zstd 帧（级别 3，流式压缩，不必先读完全部文件；ogg、png 这类已压缩的内容会被原样存入，不额外耗时）；`nlk sync --codec none` 可以关掉。
   - 手机边收边解压、边写 `<文件>.nlpart`、边算指纹，一个文件收完即校验并改名替换；任何一个文件出错时立即回报，丢掉半成品。
   - 包在写入第一个文件之前就登记为同步包，所以即使 `nlk` 在提交之前被中断，没有存档启用的包也会在下一次提交时被回收。
   - 上传期间手机上显示提示悬浮窗（系统悬浮窗，游戏里与 NetherLink 界面上都可见；不可触摸、不抢焦点）：文件数与字节进度，完成后停留 1.5 秒，失败时显示原因 5 秒。进度由 C++ 接收器上报，Java 只负责显示。
4. `sync.delete` 删除本地已经没有的文件（连同变空的目录）；`sync.commit` 更新存档启用的包并回收无人使用的包。
5. 重载（`--reload auto`）：没有变化 → 不重载；只改了（或新增了）行为包里的 `.py` → `reload python`，只热更这些模块；其他变化（资源、`manifest.json`、删文件、增删包）→ `reload addons`（刷新资源后重进存档）。游戏不在目标存档里时跳过重载，下次进入这个存档时自然加载。

**指纹缓存**：两端都按"本机路径 → (大小, 修改时间, 指纹)"缓存，大小和修改时间都没变的文件不再读取。PC 的缓存在 `%LOCALAPPDATA%\NetherLink\cache\sync-<目录指纹>.txt`，手机的在 `files/nl/sync/hashes.txt`。删除同样会体现在缓存里：每扫描一个目录就删掉这个目录下这次没扫到的条目，`sync.delete` 删除文件、回收包时也删掉对应条目，不会留下过期指纹。

**实测（KID Ultimate Drowned Titan，537 个文件、14.5 MB，x86_64 模拟器上以 ARM 翻译运行 agent）**：
- 改成数据通道之前：按 512 KiB 分批走 RPC，36 次请求，约 12 秒。
- 数据通道（1 次上传请求，整次同步 3 次请求）：信用窗口 256 KiB 时约 6 秒，2 MiB 时约 2.7 秒。
- 同一个 APK（原生库 `-O0`）下对比编码：不压缩 4.0 秒、线上 14.6 MB；zstd 2.8 秒、线上 10.4 MB（少 28%，主要是 8.5 MB 的 ogg 压不动；`.py`、`.json` 压到 20–35%）。
- 改一个 `.py` 后同步并热更：约 0.16 秒。
- 没有变化时两端缓存全部命中，约 0.11–0.17 秒。
- APK 的 debug 构建里原生库是 `-O0`；临时改成优化构建时，同一次上传从约 11.5 秒降到约 5 秒（当时仍是 256 KiB 窗口），手机上的逐字节处理受优化级别影响很大。

**与最初设计的差别**：没有做 blobs / 快照 / 原子切换 `current`，文件直接写进游戏的包目录（单个文件仍是校验后替换）；运行中的会话不固定快照，同步即生效（需要时由 AI 选择重载方式）。

存储放在 App 私有目录（`filesDir`），不需要任何存储权限。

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
9. **零人工的前提**（§6.1、§7 就绪条件），逐个厂商实测：开机广播能否拉起 agent 前台服务；授予悬浮窗权限后，能否从后台启动 `:game`；电池优化豁免后，前台服务和长连接能否保持数小时不断。
10. **配对信标能否到达手机**：常见路由器和手机热点下，App 在前台持有 `MulticastLock` 时能否收到 PC 的定向广播；收不到时，扫码等备用路径（§6.2）能否完成配对。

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
  third_party/                        # zstd（已接入，见 THIRD_PARTY_NOTICES.md）；monocypher 随 Noise 加入；asio 和 nlohmann 与 MCDevLink 用同一份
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
| **M1 关联与 CLI 骨架** | 进度（2026-12-16）：daemon、配对码配对、`launch / stop / wait / status / exec / call / logs / devices / pair` 已完成，并在模拟器上端到端验证；M2 的 `reload` 与 `world_epoch`、M3 的 `sync` 与重载分类也已完成；信标、Noise XX、`doctor` 未做。原计划分四步：① agent 前台服务 + `RuntimeHub`（已完成，spike-results #10）；② PC ↔ agent 局域网链路（已完成，#11）；③ daemon（长连接持有者、自动拉起、设备状态机）+ 逐网卡信标 + 点按配对（Noise XX、确认码、公钥固定、桌面配对窗口、扫码备用路径）+ 手机正式界面（替换 M0 临时界面：首次向导、电脑列表、扫码、就绪条件、待命页）与可选的开机自启；④ `nlk` 命令接入：`launch / stop / wait / status / devices / exec / call / doctor`，就绪条件上报，JSON 与退出码约定。§11 的预留点一次落地 | 全新手机上，AI 发起首次连接，人只点一下即完成配对；开启自动连接后手机重启、PC 重启无需再次配对，AI 能直接 `launch` 并执行代码；断开 Wi‑Fi 后能续接 |
| **M2 调试闭环** | `logs`（游标、`--wait-for`）、`shot`、`reload` 与 `world_epoch`、GameBridge 日志、日志续传与落盘 | 双端执行代码拿到结构化结果；拔掉 PC 网线 30 秒再接回，游戏会话不断、日志不丢 |
| **M3 同步与测试** | `sync`、重载分类、`nlk test`、`docs/agents.md` | Claude Code 或 Codex 只靠 `nlk` 完成"改代码 → 同步 → 热更 → 测试 → 读日志 → 截图"，过程中不需要人碰手机 |
| **U1 用户调试路线** | agent 内接入 MCDevLink `SafaiaService` 与日志环形缓冲、主页"开发者调试"入口（启动原版 dev 应用）、悬浮控制台（日志、执行） | 开发者登录开发者账号、运行已发布 Mod 时，在手机上实时看到日志并执行代码，全程不需要电脑 |
| **未来** | RelayTransport、nl-relayd、Linux 版 nlk；需要时再加 MCP 薄适配 | — |

## 15. 明确不做

- 手机上的编辑、构建、工程管理；
- 依赖或修改 MCDK；
- 让任何游戏协议跨设备传输（包括直连和字节隧道）；
- 手机在局域网上开放未加密或未认证的端口；
- 要求人在每次会话中操作手机或电脑：人工只出现在一次性准备里（§6.1）；
- 第一版的远程中转实现和 MCP；
- 以模拟玩家点击作为主要测试手段。

## 16. 用户调试路线：手机端悬浮控制台

开发者有时需要自己测试：登录开发者账号、在 dev 版里运行已发布的 Mod、边玩边看日志、临时执行几行代码。这条路线由人操作，不经过 PC，也不需要 AI。

### 16.1 与 AI 工作流路线的区别

| | AI 工作流路线 | 用户调试路线 |
| --- | --- | --- |
| 谁在操作 | PC 上的 AI（`nlk`） | 手机前的开发者 |
| 游戏怎么启动 | NetherLink 宿主原地加载 dev 版（§7），跳过网易 SDK，离线进世界 | 直接启动手机上**原版 dev 应用**（`com.netease.mctest`），按游戏自己的流程登录、选 Mod、进世界 |
| 为什么这样启动 | 自动化不能依赖登录 | 已发布的 Mod 需要真实登录；SDK 登录在宿主中会崩溃（mpay 按宿主包名查资源），所以不托管 |
| 日志 | 游戏内运行时与 Safaia | Safaia（agent 内的 MCDevLink，本机连接游戏） |
| 执行代码 | 游戏内运行时 `py.exec`，结构化结果 | Safaia `run_client` / `run_server`（protocol 22/23），输出以日志形式回传，没有结构化结果 |
| 界面 | PC 上的 `nlk` 与配对窗口 | 手机端悬浮控制台 |

两条路线共用同一个 agent 与同一份日志环形缓冲。用户路线运行时，PC 侧（如已连接）仍可用 `nlk logs` 读到这些日志；`nlk launch` 等由 AI 控制游戏的命令返回 `game_not_running`，并在提示中说明当前是用户在操作原版 dev 应用。

### 16.2 流程

1. 主页"开发者调试"入口：打开悬浮控制台开关，点"启动原版 dev 应用"（用其启动意图打开，不注入、不修改原版应用）；
2. 开发者在游戏里登录、选择 Mod、进入世界；
3. agent 内的 `SafaiaService` 按实测稳定的配置（§8）在本机与游戏建立连接，日志进入带序号的环形缓冲；
4. 悬浮控制台实时显示日志；输入的代码经 Safaia 在客户端或服务端执行，输出出现在日志流中；
5. 开发者离开游戏后，悬浮控制台自动收起；在通知栏或主页关闭。

### 16.3 悬浮控制台（已实现，模拟器验证）

- **实现**：:agent 进程中的 `TYPE_APPLICATION_OVERLAY` 悬浮窗（`agent/console/ConsoleOverlay`），复用"后台启动游戏"已经需要的悬浮窗权限（§7 就绪条件）。开关持久保存，agent 重启后恢复；通知栏有"关闭控制台"。
- **入口**：主页"开发者调试"卡片。"启动 dev 版"先打开控制台，再用原版 dev 应用自己的启动入口打开它；"只开控制台"只开控制台。主页的游戏卡片只属于 AI 路线，空闲时不再有启动按钮；手动测试 AI 路线的入口在诊断页（"测试 AI 启动"，离线进测试世界）。
- **收起态**：可拖动的小圆钮，松手贴边；状态点表示是否连上游戏，角标显示未读错误数；只占自己那一小块，不拦截游戏的触摸。
- **展开态**：标题、页签和操作合成一行。
  - **默认大小**：横屏在右上角，约四成宽、六成高；竖屏在底部，约四成高。
  - **调整**：按住标题栏拖动；左、右、下边和两个下角都能拖动改大小；横竖屏各记一份。透明度在 100%、80%、60% 之间切换。
  - **日志**：
    - 按错误、警告筛选，搜索按需展开，暂停跟随，复制，清空；错误行高亮，traceback 合成一条，可以折叠，长按复制全文。
    - 只有停在底部时才跟随最新（ListView transcript 模式）。往上翻时停在原处并出现"回到最新"；旧行从头部删除时，正在看的那一行保持不动。
  - **执行**：上面写代码，客户端或服务端切换，历史记录收在"历史"里；下面的输出区只显示这次执行之后到达的日志，不跳页。
- **焦点**：只有点了输入框才获取输入焦点；返回键先交还焦点，不影响游戏操作。
- **日志管线与性能上限**：
  - **原生**（`SafaiaBridge`）：Safaia 的日志是碎片化推送的，例如 `print` 的内容和换行符分两帧到。agent 在原生侧按行拼接，按 traceback 与 `[ERROR]` / `[WARN` 分级，写入带序号的环形缓冲（4000 行、4 MB；单行超过 16 KB 截断）。按序号增量读取时直接定位起点，不从头遍历。
  - **界面**：每 250 ms 在后台线程拉取一次，最多 500 行；JSON 中的非 ASCII 全部转义，交给 `NewStringUTF` 一定安全。界面只保留 3000 条，超出的头部一次删除。不筛选时直接用全量列表，不复制。每条的富文本和小写全文只构建一次；单条显示最多 4000 字。面板收起时不刷新列表。
- **托管游戏的移动网络提醒**：dev 版 `MainActivity` 注册的网络监听在 Wi-Fi 断开时弹 AlertDialog。宿主中它拿到的 Context 不是 Activity，没有窗口令牌，会让整个游戏进程崩溃，所以宿主不注册它（`NlGameActivity.registerReceiver`）。模拟器上关闭再打开 Wi-Fi，游戏进程保持运行。

### 16.4 待验证

- Safaia 放在同一应用的 `:agent` 进程中：连接**自建宿主中的游戏**已在模拟器上验证（会话就绪、日志与执行正常）；连接**原版 dev 应用**（不同 uid，需要真实登录）还没有验证（§12 第 2 项的后半部分）；
- 原版 dev 应用在登录前后、进出世界时，Safaia 连接何时建立、断开后能否自动恢复；
- 悬浮窗在全屏游戏上的显示与触摸穿透在各厂商上的表现。

