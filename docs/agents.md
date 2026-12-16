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
nlk sync .\mods\MyMod --json                                # 同步 Mod 并按改动自动重载（见下）
nlk launch --reuse --json                                   # 唤起游戏并等到进入世界；已在世界里时直接返回
nlk exec --side server -f tests/spawn_case.py --json        # 在服务端执行测试入口（-c 只用于单行代码）
nlk logs --limit 1 --json                                   # 记下游标 data.next
nlk logs --since <next> --wait-for "\[NL_TEST\]" --timeout 30 --json   # 等到结构化结果出现
nlk reload python --json                                    # 热更改过的 Python 模块；data.failed 里是热更失败的模块（退出码 6）
nlk reload world --json                                     # 重进存档（addons：先重载资源）；返回时已重新进入，world_epoch 变大
nlk status --json                                           # 游戏阶段、world_epoch、会话时间线
nlk stop --json                                             # 结束游戏
```

- **第一次连接手机**：`nlk launch` 等需要设备的命令在还没有配对过手机时，会在电脑上弹出配对窗口，并以退出码 10 返回。
  把 `error.user_steps` 原样转告用户（扫码，或在手机上输入 6 位配对码），用户做完后执行 `error.then`。之后手机重启、电脑重启都不需要再配对。
- **`exec` 的结果**：`data.value`（表达式的值，或语句里赋给 `_result` 的值）、`data.stdout`、`data.exception`（含 traceback）分开给出。
  代码抛异常时外层仍是 `ok:true`，退出码 6；游戏没运行时退出码 4，按 `error.then` 先 `nlk launch --reuse`。
- **日志**：按序号游标读取。`--since N` 只看 N 之后的行，结果里的 `next` 是下一次的游标；不带 `--since` 时 `--wait-for` 只看命令开始之后的新行。
  等不到时退出码 5，`data.recent` 是最近读到的几行，`error.then` 是接着等的命令。
- 在 Mod 里预留测试入口，用一行 `[NL_TEST] {"case":"...","ok":true,...}` 输出结果，比看截图、模拟点击可靠得多。
- 手机上的游戏日志同时显示在手机的悬浮控制台里（开发者调试路线），两边读的是同一份缓冲。
- 后台的 `nlk daemon` 由第一条需要它的命令自动拉起，一般不需要手动管理；`nlk daemon status` 查看它的状态。
- `reload python` 只热更已经加载、并且源文件比上次重载新的模块；只想更新指定模块时用 `--module <名>`（可重复）。
  改了 `manifest.json`、实体或方块定义等资源时用 `reload addons`；改了存档或需要从头初始化时用 `reload world`。安卓上重进存档约需 15–20 秒。
- **部署 Mod 用 `nlk sync <目录>`**：目录可以是一个包（有 `manifest.json`），也可以是放着若干包的目录（例如 `behavior_pack_x`、`resource_pack_x`）。
  - 只传有变化的文件；这次同步的包就是手机上启用的全部包，本地删掉的文件和包在手机上也会删掉。
  - `--reload auto`（默认）：只改了行为包里的 `.py` → 只热更这些模块（`data.reload.updated / failed`，有失败时退出码 6，游戏继续运行旧代码）；
    其他改动（资源、`manifest.json`、删文件、增删包）→ 重进存档（约 15 秒，`data.reload.world_epoch` 变大）；没有改动 → 不重载。
  - 游戏没在世界里时只同步、不重载（`data.reload.skipped`），下一次 `nlk launch` 进世界时自动带上这些包。
  - 想自己决定时用 `--reload none|python|addons|world`；`--dry-run` 只看会改什么。
  - 不要自己改手机上的文件、也不需要打包成 `.mcs`：普通 `.py` 可以直接加载和热更。
- `shot`、`test` 还在开发中（`nlk schema --json` 中 `available: false`），不要调用。
