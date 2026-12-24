# NetherLink：给 AI Agent 的使用说明

`nlk` 让 PC 上的你驱动安卓手机上运行的游戏：唤起游戏、同步 Mod、在客户端或服务端执行 Python、读日志、截图。
源码和工作环境都在 PC 上；手机只负责运行游戏。

## 先确认能做什么

- `nlk schema --json` 列出所有命令、参数、退出码和错误码。`available: false` 的命令在当前构建中还不能用，不要调用。
- `nlk help <命令>` 查看单个命令的用法。

## 调用约定

1. **始终加 `--json`**（或设置环境变量 `NLK_JSON=1`）。stdout 只会有一个 JSON 对象：
   - 成功：`{"ok":true,"command":"...","data":{...},"elapsed_ms":N}`
   - 失败：`{"ok":false,"command":"...","error":{"code":"...","message":"...","hint":"...","retryable":false,"needs_user_action":false},"elapsed_ms":N}`
   - 带 `--follow` 的命令每行输出一个 JSON 对象（NDJSON）。
2. **先看退出码再看内容**：

   | 退出码 | 含义 | 你应该怎么做 |
   | --- | --- | --- |
   | 0 | 成功 | 继续 |
   | 1 | 其他失败 | 读 `error.code` 和 `error.hint` |
   | 2 | 用法错误 | 修正参数，不要原样重试 |
   | 3 | 设备不在线或链路不可用 | 运行 `nlk doctor`，必要时请用户检查手机 |
   | 4 | 游戏未运行或状态不对 | 先 `nlk launch` 或 `nlk status` |
   | 5 | 超时 | 可以适当放宽 `--timeout` 后重试一次 |
   | 6 | 你执行的 Python 抛了异常 | 结果和 traceback 在 `data` 里，修代码 |
   | 10 | 需要用户介入 | **停止重试**，把 `error.message` 转告用户，等用户确认后再继续 |

3. **大内容走文件**：截图、完整日志写到磁盘，JSON 里只给路径，用你自己的文件工具读取。
4. **不会有交互提示**。所有等待都有 `--timeout`；用 `--wait`、`--until` 代替自己写轮询。
5. `--request-id <id>` 目前只是被接受，还不保证幂等：网络中断后重试，有副作用的命令可能再执行一次。

## 推荐工作流

```text
nlk sync ./mods/MyMod --json                                # 同步 Mod 到当前存档，并按改动自动重载（见下）
nlk launch --reuse --json                                   # 唤起游戏并等到进入世界；已在世界里时直接返回
nlk exec --side server -f tests/spawn_case.py --json        # 在服务端执行测试入口（-c 只用于单行代码）
nlk logs --limit 1 --json                                   # 记下游标 data.next
nlk logs --since <next> --regex 'Error|Traceback' --exclude 'heartbeat|DEBUG' --json
nlk logs --since <next> --wait-for "\[NL_TEST\]" --timeout 30 --json   # 等到结构化结果出现
nlk reload python --json                                    # 热更改过的 Python 模块；data.failed 里是热更失败的模块（退出码 6）
nlk reload world --json                                     # 重进存档（addons：先重载资源）；返回时已重新进入，world_epoch 变大
nlk status --json                                           # 游戏阶段、world_epoch、会话时间线
nlk stop --json                                             # 结束游戏
```

- **第一次连接手机**：`nlk launch` 等需要设备的命令在未配对时发起配对，以退出码 10 返回。Windows 弹窗，macOS 交互终端显示二维码；JSON 模式下直接提示 6 位码和 `data.address`，不要转发含一次性令牌的 `data.uri`。
  把 `error.user_steps` 原样转告用户（扫码，或在手机上输入 6 位配对码），用户做完后执行 `error.then`。之后手机重启、电脑重启都不需要再配对。
  如果当前运行环境会在命令结束时终止后台子进程（例如禁止脱离的 Windows Job Object），`nlk` 会返回退出码 3 而不是打开即关的配对窗口：先以后台常驻方式拉起 `nlk daemon run` 再 `nlk pair`，或运行 `nlk pair --wait`（USB 用 `nlk pair --usb --wait`）保持配对窗口直到连接完成。
  手机重启后默认请用户打开一次 NetherLink，已配对设备会自动重连。开机自动连接是可选设置，不是调试前提。
- **`exec` 的结果**：`data.value`（表达式的值，或语句里赋给 `_result` 的值）、`data.stdout`、`data.exception`（含 traceback）分开给出。
  打印的内容和异常堆栈同时写进游戏日志，之后读 `nlk logs` 会再看到一次。
  代码抛异常时外层仍是 `ok:true`，退出码 6；游戏没运行时退出码 4，按 `error.then` 先 `nlk launch --reuse`。
- **日志**：先用 `--regex` 命中、`--exclude` 剔除噪声，也可用 `--grep` 匹配字面量。多个条件须同时满足，排除优先。
  `--limit` 是过滤前扫描条数（默认 200，最多 2000）。即使没有命中，也用 `data.next` 作为下次的 `--since`，避免重复读取。
  默认 `--mode auto`：过滤结果不超过 50 行且 JSONL 不超过 8 KiB 时直接返回；否则只返回摘要和 `data.file` 绝对路径。
  看到文件时，优先用 `rg -m 10 --max-columns 300 'Error|Exception' <文件>` 定位，**不要把整个文件读进上下文**。文件满 24 小时后在后续读取日志时自动清理，不需要手动删除。
  `--mode file` 强制落盘；只有明确需要全部输出时才用 `--mode inline`。不带 `--since` 时 `--wait-for` 只看命令开始后的新行。
  等不到时退出码 5，`data.recent` 或 `data.file` 提供最近记录，`error.then` 是接着等的命令。
- **玩家操作与 UI 回归**（需要配套新版 APK 和 CLI，只用于自己的离线测试存档）：
  1. 先 `nlk observe --shot --json` 读世界、玩家位置/视角、屏幕栈和截图路径。界面切换时栈可能暂为空，先等目标。
  2. `nlk ui list --json` 看屏幕全名；`nlk ui tree --limit 12 --json` 默认列交互控件，`--all` 包括其他节点。按 `next` 用 `--offset` 翻页，不要把整棵树灌进上下文。
  3. `nlk ui find --text 商店 --json` 或 `nlk ui inspect --path panel/start --json`。路径可用唯一后缀；文本优先精确匹配，否则子串匹配。重名时用更长路径，不猜坐标。
  4. `nlk ui click --text 商店 --screen hud.hud_screen --shot --json`。引擎接受输入不等于功能正常！用 `nlk ui wait --text 确认购买 --timeout 5 --json` 或 Mod 内断言验证。HUD 内切页时顶层名可能不变。
  5. 找不到结构信息时才按图操作：`nlk input tap 0.5 0.3`，默认全画面比例；`--unit ui` 对应控件 center，`--unit px` 是原图像素，不是缩略图。`nlk input swipe 0.7 0.6 0.3 0.6 --duration 400` 在游戏窗口滑动。可用 `nlk input key inventory`、`nlk input back`、`nlk input walk_to 2 3 --observe`。
  6. 重复场景用 `nlk act -f steps.json --observe --shot --json`，例如 `[{"type":"click","path":"panel/start"},{"type":"wait_ui","text":"确认购买"}]`。一次 1–32 步，默认总时限 10 秒，最多 60 秒。失败看 `data.index`（从 0 开始）和 `data.completed`。不自动回滚，不要盲目重放；用 `nlk act --cancel` 停止。同步、重载和输入不要并发。
- 在 Mod 里预留测试入口，用一行 `[NL_TEST] {"case":"...","ok":true,...}` 输出业务断言；触控验证交互，服务端状态验证实际效果。
- 手机上的游戏日志同时显示在手机的悬浮控制台里（开发者调试路线），两边读的是同一份缓冲。
- 后台的 `nlk daemon` 由第一条需要它的命令自动拉起，一般不需要手动管理；`nlk daemon status` 查看它的状态。
- `reload python` 只热更已经加载、并且源文件比上次重载新的模块；只想更新指定模块时用 `--module <名>`（可重复）。
  改了 `manifest.json`、实体或方块定义等资源时用 `reload addons`；改了存档或需要从头初始化时用 `reload world`。安卓上重进存档约需 15–20 秒。
- **部署 Mod 用 `nlk sync <目录>`**：目录可以是一个包（有 `manifest.json`），也可以是放着若干包的目录（例如 `behavior_pack_x`、`resource_pack_x`）。
  - 只传有变化的文件，压缩后一次发完；手机上的包名是 manifest uuid 去掉横线，结果里的 `source` 是你的目录名。
  - 同步期间手机上会显示进度悬浮窗，告诉用户正在同步，不需要你另外提示。
  - 这次同步的包就是目标存档启用的全部包；本地删掉的文件和包在手机上也会删掉。
  - 目标存档：`--world <id>`；不给时是游戏正在运行的存档，游戏没运行时是默认存档 `netherlink_test`。
  - `--reload auto`（默认）：只改了行为包里的 `.py` → 只热更这些模块（`data.reload.updated / failed`，有失败时退出码 6，游戏继续运行旧代码）；
    其他改动（资源、`manifest.json`、删文件、增删包）→ 重进存档（`data.reload.world_epoch` 变大）；没有改动 → 不重载。
  - 游戏不在目标存档里时只同步、不重载（`data.reload.skipped`），下一次 `nlk launch --world <id>` 进入时自动带上这些包。
  - 想自己决定时用 `--reload none|python|addons|world`；`--dry-run` 只看会改什么。
  - 不要自己改手机上的文件、也不需要打包成 `.mcs`：普通 `.py` 可以直接加载和热更。
  - 可以一次给多个目录：`nlk sync ./mods/A ./mods/B --world x`，它们的包合起来是存档启用的全部包；不同目录里有相同 uuid 的包时报错（退出码 2）。
- **MCDevTool 工程**：工程目录里有 `.mcdev.json` 时，不带 `--world` 的 `nlk launch` 和不带目录的 `nlk sync` 都按它工作，等同 `mcdk run`：
  ```text
  nlk launch --json                     # 同步 included_mod_dirs 的全部 Mod，按配置设置并进入存档 world_folder_name
  nlk sync --json                       # 改完代码后增量同步 + 自动重载
  nlk launch --set game_mode=0 --json   # 临时覆盖配置（可重复；值按 JSON 解析）
  ```
  - 结果里 `data.project` 给出读取的配置文件、存档、Mod 目录，以及 `ignored`（PC 专用的键）、`unsupported`（地图工程、实验玩法等，未生效）、`unknown`。
  - `reset_world: true` 时每次 `launch` 都重新生成存档；想保留当前进度用 `--reuse`（游戏已在这个存档里时不重置）。
  - 配置不在当前目录时用 `--project <目录>` 或 `--config <文件>`；`--no-sync` 只进入存档不同步。
- **USB 路线（可选）**：手机和电脑连不进同一个局域网时，用户打开手机的 USB 调试、插上线后：
  ```text
  nlk usb on --json        # 让 daemon 用 adb reverse 维持数据线隧道（记住设置；找不到 adb 时按 error.hint 处理）
  nlk pair --usb --json    # 未配对时：经 adb 把配对请求发到手机，按 user_steps 请用户在手机上点“确认连接”
  ```
  之后命令不变，全部流量走数据线；`nlk status` 显示 `(online, usb)`，`data.device.link.route` 是 `usb` 或 `lan`。拔线后自动回到局域网，插上后自动切回 USB。
- **存档会一直留在手机上，先复用，用完要删**。`--world` 写一个还不存在的 id 就会多出一个存档，所以：
  - 平时用默认的 `netherlink_test`；同一个项目固定用一个 id，不要每次测试起一个新名字。
  - 想要干净的环境，用 `nlk launch --fresh` 把同一个存档重新生成，不用换 id。
  - 确实需要一次性存档时，id 用 `tmp_` 开头，测完在同一个任务里删掉。
  ```text
  nlk world list --json                                        # 各存档的设置、启用的包、in_use、size_bytes、last_played
  nlk world create titan --type flat --mode creative --json    # 只写设置，第一次进入时生成
  nlk sync ./mods/Titan --world titan --json                   # titan 启用这个 Mod 的包
  nlk launch --world titan --json
  nlk launch --world titan --fresh --json                      # 删掉存档数据重新生成（游戏在这个存档里时先结束）
  nlk world remove tmp_a tmp_b --json                          # 一次删多个；不再有存档使用的包一起删除
  ```
  - 删除不能恢复。自己在本次任务里建的直接删；其他存档先把清单（id、名称、大小、最后游玩时间）给用户确认。
    `configured: false` 的存档没有经过 NetherLink 配置，可能是用户在游戏里自己建的，不要主动删。
  - 正在使用的存档不能 `remove` / `reset`（退出码 4，按 `error.then` 先 `nlk stop`）。删多个时一个失败不影响其他，逐项结果在 `data.results`。
  - `size_bytes`、`last_played`（毫秒时间戳）需要新版 APK，没有这两个字段时不要据此判断。
- **截图**：`nlk shot --json` 把当前游戏画面存到本机，`data.path` 是图片路径，用你自己的文件工具打开看。
  - 默认长边 960 像素（1080p 横屏得到 960×432），够看清界面又不占太多上下文；只想确认大致状态时用 `--max-edge 480` 更省。
  - 看局部用 `--region 左,上,宽,高`（占整个画面的比例，0–1）：先按原始分辨率裁剪再缩放，所以放大看局部时细节最多，
    例如 `--region 0,0,1,0.15` 顶部一条、`--region 0.3,0.82,0.4,0.18` 快捷栏、`--region 0.25,0.25,0.5,0.5` 中间。
  - 结果里 `full_width/full_height` 是原始画面尺寸，`region_px` 是区域在原始画面上的像素矩形：图上 (u, v) 在全屏上是
    (`region_px.x + u * region_px.width / width`, `region_px.y + v * region_px.height / height`)。
  - `--scale` 可代替 `--max-edge` 按比例缩放；`-o` 指定路径；`--format jpg` 文件更小（上下文占用只取决于像素尺寸）。
  `nlk launch`、`nlk reload world` 在加载界面关闭后才返回，可以接着截图；刚进入的一两秒画面可能还在淡入。
- **测试**：在 Mod 或测试文件里输出结果行，然后用 `nlk test` 收集。
  ```python
  import _netherlink as nl                    # NetherLink 宿主里才有；也可以直接 print('[NL_TEST] ' + json.dumps({...}))
  nl.test('spawn', entity_id is not None, entity=entity_id)   # 一个用例：case、ok，其余字段原样带回
  nl.test_done()                              # 必须：nlk test 收到这一行才返回（异步测试在最后一个回调里调用）
  ```
  ```text
  nlk test tests/spawn_case.py --json         # 默认在服务端执行；--side client 在客户端
  nlk test tests/spawn_case.py --repeat 5     # 查不稳定的用例：summary.flaky
  ```
  `data.runs[].cases` 是每个用例，`data.summary` 是汇总。全部通过退出码 0；有用例失败或测试代码抛异常退出码 6（看 `cases` 里 `ok:false` 的项或 `exception`）；
  没等到 `done` 退出码 5（检查测试是否漏调 `test_done()`，或用 `--until <正则>` 指定别的结束行）。
  测试里不要一次生成大量实体或 Boss 级生物：手机性能有限，容易把游戏卡死。
- **性能**：游戏卡、掉帧时用数据说话，不要靠猜。
  ```text
  nlk fps --json                                   # 当前帧率 data.fps
  nlk fps --seconds 10 --json                      # 连续读 10 秒，另给 data.average、data.min、data.samples
  nlk profile --seconds 10 --json                  # 采样客户端 Python 10 秒，返回最耗时的函数（默认只含你的 Mod）
  nlk profile --side both --seconds 10 --json      # 客户端和服务端同时采样：data.sides 分别给耗时，rows[].side 标明来自哪端
  nlk profile --side server --sort total --json    # 只采服务端；--sort total 按含被调用函数的总耗时排，calls 按次数
  nlk profile start --seconds 60                   # 自己操作或跑测试时手动框住：start → 操作 → stop
  nlk profile stop --json
  ```
  `data.rows[]` 是 `file / line / name / calls / own_ms / total_ms / callers`，`data.python_ms`、`data.mod_ms` 是这段时间里 Python 和你的 Mod 用掉的毫秒数（双端时在 `data.sides.client`、`data.sides.server` 里）。
  采样开着时游戏明显变慢（模拟器上见过掉到个位数帧），数字用来比较高低和改前改后，不是真实耗时，也不要边采样边读帧率；`--all` 包含引擎脚本，`--top` 调整条数（默认 20，双端时每端各取这么多，别一次要太多）。
  `start` 后忘了 `stop` 也没关系，超过 `--seconds` 会自动停。
- `doctor` 还在开发中（`nlk schema --json` 中 `available: false`），不要调用。
