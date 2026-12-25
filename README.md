<h1 align="center">
  <img src="docs/assets/netherlink.webp" width="100%" alt="NetherLink">
</h1>

<p align="center">
  <strong>在电脑上写 Mod，在安卓版《我的世界》里调试。</strong>
</p>

<p align="center">
  <a href="#构建您的-ai-时代工作流">AI 工作流</a> ·
  <a href="#快速上手">快速上手</a> ·
  <a href="#第一次调试">第一次调试</a> ·
  <a href="#同步与热重载">同步与热重载</a> ·
  <a href="#自动化测试">自动化测试</a> ·
  <a href="#远程调试mcp-与网页后台">远程调试</a> ·
  <a href="#常见问题">常见问题</a> ·
  <a href="CHANGELOG.md">更新日志</a>
</p>

NetherLink 让你从 Windows 或 [macOS（测试版）](docs/macos.md) 终端调试网易《我的世界》安卓版 Mod。游戏跑在安卓手机或模拟器上。你在电脑上改完脚本，运行一次 `nlk sync`，就能在游戏里验证改动。

- **同步 Mod**：只上传有变化的文件。只改行为包里的 Python 时，热重载已加载的模块；资源变化时自动重进存档。
- **排查问题**：分别在客户端和服务端执行 Python，查看返回值、日志和异常栈，把游戏截图保存到电脑。
- **复现与回归**：为不同 Mod 指定测试存档，重复运行用例。命令支持 `--json`，方便脚本、Codex 和 Claude Code 读取结果。

## 构建您的 AI 时代工作流

用 Codex 或 Claude Code 开发 Mod 时，我们推荐搭配 MCDK Assistant 和 MCDK：**先查文档，在 PC 上快速调试，再到安卓上验证**。NetherLink 也可以独立使用。

| 开发阶段 | 推荐工具 | 能做什么 |
| --- | --- | --- |
| 写代码前查资料 | **[MCDK Assistant](https://github.com/GitHub-Zero123/mcdk-assistant)** | 通过 MCP 让 AI 检索网易 ModAPI 文档、查找原版资源、审查 Python 代码。推荐从轻量版 `mcdk-asst-lite` 开始。 |
| 在 PC 上快速调试 | **[MCDK（MCDevTool）](https://github.com/GitHub-Zero123/MCDevTool)** | 用 `mcdk` 启动本地测试世界、挂载 Mod，支持 Python 热更新和 JSON UI 热重载。 |
| 在安卓上复测 | **[NetherLink](#快速上手)** | 用 `nlk` 同步同一份 Mod，执行测试、读取日志、截图，排查只在安卓端出现的问题。 |

配置好三款工具后，可以这样给 AI 布置任务：

> 这个按钮在 PC 上正常，手机上却点不动。先用 MCDK Assistant 查 JSON UI 文档，检查按钮的触摸区域和遮挡关系。修改后用 MCDK 在 PC 上验证布局，再用 NetherLink 同步到安卓测试存档。我会在手机上点一次按钮，请对照截图和事件日志判断问题是否解决。

## 快速上手

### 1. 准备电脑和安卓设备

| 环境 | 需要准备 |
| --- | --- |
| Windows x64 | `nlk.exe`，将它所在的目录加入 `PATH` |
| macOS 14+（测试版） | Apple Silicon 或 Intel 版 `nlk`，详见 [Mac 使用说明](docs/macos.md) |
| 安卓手机或模拟器 | Android 11 或更高版本，支持 `arm64-v8a`，安装同版本的 `NetherLink-<版本>.apk`（Mac CLI 包不含 APK） |
| 游戏 | 在同一台安卓设备上预装网易《我的世界测试版》（`com.netease.mctest`）；已验证 **3.9.x、3.10.x**，其他版本由用户在 App 里确认后使用 |

[从源码构建电脑端工具和安卓应用](docs/build.md)。Windows 用户还可构建[原生桌面工作台（预览版）](docs/gui.md)，一边查看日志和设备，一边在终端使用 `nlk`。NetherLink 使用设备上已安装的开发版，不包含游戏本体，也不需要安装 PC 版或 MCDK。

### 2. 首次配对

> [!WARNING]
> 当前调试连接尚未加密，配对的电脑可以在游戏中执行代码。只在可信的局域网中使用，不要分享二维码、配对码或将端口开放到公网。

让手机和电脑接入同一局域网。打开安卓端 NetherLink，按向导确认游戏版本、设置后台运行权限。在电脑的 PowerShell 中运行：

```powershell
nlk pair
```

在安卓端「连接电脑」页面扫描电脑上的二维码（Windows 弹窗、macOS 终端），或输入 **6 位配对码**。配对码 5 分钟内有效。看到「已连接」后，点击「完成」。

`nlk pair` 发起配对后会立即返回退出码 `10`，表示等待你在安卓端操作。配对成功后设备会记住这台电脑，打开 App 后自动连接，断线会重试。手机重启后默认需要打开一次 App；需要无人值守时，可在「设置 → 连接」开启「开机自动连接电脑」。

### 3. 启动测试世界

```powershell
nlk devices
nlk launch --reuse
nlk status
```

首次启动会创建默认离线存档 `netherlink_test`。`nlk launch --reuse` 会等到进入世界才返回；游戏已在运行时不会重复启动。看到 `nlk status` 中的 `phase` 为 `in_world` 就可以调试。测试时请保持设备解锁、游戏在前台。

## 第一次调试

玩家明明进了世界，服务端却没触发预期事件？先对比两端的世界 ID，再看服务端的玩家列表。不需要先安装自己的 Mod。

```powershell
nlk exec --side client -c "import mod.client.extraClientApi as c; _result = c.GetLevelId()"
nlk exec --side server -c "import mod.server.extraServerApi as s; _result = s.GetLevelId()"
nlk exec --side server -c "s.GetPlayerList()"
```

前两条命令应返回相同的世界 ID。客户端和服务端分别保留各自的变量，所以第三条可以直接使用服务端刚导入的 `s`。表达式直接返回值，多条语句用 `_result` 指定返回值；多行脚本用 `-f` 传入文件。

```powershell
nlk logs --limit 50                  # 最近 50 行游戏日志
nlk logs --regex 'Error|Traceback' --exclude 'DEBUG|heartbeat' --json
nlk shot -o .\game.png               # 把当前游戏画面保存到电脑
nlk exec --side server -c "s.GetPlayerList()" --json
```

JSON 输出将返回值、打印输出和异常分开放在 `data.value`、`data.stdout`、`data.exception`。Python 抛异常时退出码为 `6`，即使外层 `ok` 为 `true`，也要检查 `data.exception.traceback`。

`nlk logs` 默认过滤后超过 50 行或 8 KiB 就写入临时 JSONL 文件，只返回摘要和路径。用 `--mode file` 强制写文件，或用 `--mode inline` 直接输出全部结果。临时文件满 24 小时后在下次读取日志时清理。

## 游戏操作与 UI 测试

使用配套版本的 CLI 和 APK，在已进入世界的前台游戏中执行。操作通过 NetherLink 发送，不需要 ADB 或无障碍权限。

```powershell
nlk observe --shot --json             # 玩家状态、界面栈、画布大小和截图路径
nlk ui tree --limit 12 --json         # 当前屏幕的交互控件
nlk ui find --text "商店" --json
nlk ui click --text "商店" --shot --json
nlk ui wait --text "确认购买" --timeout 5 --json
```

按钮名称取决于具体 Mod。可按控件路径点击，或直接模拟触屏、按键和短距离移动。参见[游戏自动化指南](docs/automation.md)。

## 同步与热重载

假设 `.\mods\MyMod` 里有一个行为包和一个资源包，各自包含 `manifest.json`。也可以直接指定单个包目录。下面为这个 Mod 准备一个独立的创造模式超平坦存档：

```powershell
nlk world create mymod --type flat --mode creative
nlk sync .\mods\MyMod --world mymod --dry-run
```

> [!IMPORTANT]
> 同步会用本次目录里的包**替换目标存档启用的整套包**，并删除已从本地移除的同步文件。需要同时启用行为包和资源包时，请同步它们的父目录。先用 `--dry-run` 确认变更。

确认后执行同步，再进入存档。切换存档会结束之前的游戏会话，第一次进入时才会生成新世界。

```powershell
nlk sync .\mods\MyMod --world mymod
nlk launch --world mymod --reuse
```

之后每次保存改动，重新运行上面的 `nlk sync` 即可。无需重新打包，也不用每次都执行 `launch`。

| 改动 | 默认处理方式 |
| --- | --- |
| 只修改或新增行为包里的 `.py` | 热重载已加载的相关模块，不退出世界 |
| 修改资源、`manifest.json`，删除文件或增删包 | 刷新资源并重新进入存档 |
| 没有改动 | 不重载 |
| 游戏不在目标存档中 | 只同步，下次进入时加载 |

不指定 `--world` 时，`nlk sync` 默认同步到当前存档，游戏未运行时则同步到 `netherlink_test`。用 `nlk world list` 可以查看各存档启用的包。需要重新执行初始化逻辑时，运行 `nlk reload world` 重进存档。

## 自动化测试

在电脑上新建 `check_players.py`，检查服务端是否能看到玩家：

```python
import _netherlink as nl
import mod.server.extraServerApi as server

players = server.GetPlayerList()
nl.test('player_joined', len(players) > 0, players=len(players))
nl.test_done()
```

保持游戏在世界中，运行：

```powershell
nlk test .\check_players.py --repeat 3 --json
```

默认在服务端执行。查看 `data.summary` 获取汇总，`data.runs` 里有每轮结果。异步测试要在最后一个回调里调用 `nl.test_done()`，否则命令会一直等到超时。

调试结束后，运行 `nlk stop` 关闭游戏。下次用 `nlk launch --world mymod --reuse` 回到这个存档。

## 远程调试：MCP 与网页后台

除了在自己电脑上用 `nlk`，也可以把它放进 Docker 容器，跑在服务器或托管平台上。Claude 网页版、手机版这类不能运行终端命令的 Agent，也能直接操作你手机里的游戏。

```
Agent ── HTTPS + 令牌 ──> 容器（MCP 服务 + nlk） <── Tailscale ── 手机
浏览器 ── Tailscale ────> 容器（网页后台）
```

| 功能 | 说明 |
| --- | --- |
| **MCP 服务** | Agent 可以启动游戏、看日志和截图、查找和点击控件、模拟触屏和移动。截图直接作为图片返回 |
| **推送 Mod** | Agent 把文件流式写进手机，只传有变化的部分，容器不保存项目。推送整个 Mod 前先预览改动 |
| **查 API 文档** | 内置 [MCDK Assistant](https://github.com/GitHub-Zero123/mcdk-assistant) 的资料库，可查网易 ModAPI、事件、枚举、Bedrock Wiki 和 Script API，手机不在线也能用 |
| **网页后台** | 用浏览器打开桌面工作台的界面，看日志、截图，配对手机。需要用户名和密码，只在 Tailscale 网络内开放 |
| **Tailscale** | 手机和服务器不必在同一局域网，连接由 Tailscale 加密。在后台或命令行打开登录链接即可接入 |
| **两种认证** | Claude 可以用 OAuth 登录（输入后台的用户名和密码），也可以填写固定的 MCP 令牌 |
| **权限控制** | 工具按 `read`、`control`、`sync`、`exec`、`worlds` 分组开放；执行任意 Python 和增删存档默认关闭 |

容器不需要 root 或特权。装好 Git 和 Docker 后，在仓库目录运行：

```bash
git submodule update --init --recursive
cd docker
docker compose up -d --build
docker compose exec netherlink nlkctl show
```

最后一条命令显示 MCP 令牌和后台的登录信息。在这台机器上打开 `http://localhost:8081/` 登录，连接 Tailscale，再配对手机、接入 Agent。`nlkctl` 还可以更换令牌和密码、调整权限，立即生效。

> [!WARNING]
> 拿到 MCP 令牌的人就能操作你手机里的游戏、替换测试存档启用的 Mod。用 OAuth 登录的 Agent 也有同样的权限。不要分享令牌，怀疑泄露时立即运行 `nlkctl mcp token` 更换，并用 `nlkctl mcp revoke all` 让已登录的 Agent 全部退出。

- [完整部署说明](docs/server.md)：连接手机和 Claude、权限、推送 Mod、常见问题
- [在 Altare 等单容器平台上运行](docs/altare.md)：使用 GitHub Actions 自动构建的一体化镜像

## 常见问题

**没有安卓手机也能用吗？**

可以。已验证的环境是 Android Studio 的 Android 15（API 35）Google APIs x86_64 模拟器，镜像支持 ARM64 转译。模拟器里选「输入配对码」；如果找不到电脑，可手填 `10.0.2.2:47100`。

**手机找不到电脑怎么办？**

确认两端在同一局域网，电脑防火墙允许 `nlk` 接收入站连接。也可以在「输入配对码」下手填配对窗口或终端显示的电脑地址。配对码过期后重新运行 `nlk pair`。

**手机和电脑不在同一局域网怎么办？**

用 [Docker 部署](#远程调试mcp-与网页后台)，让手机和容器加入同一个 Tailscale 网络，然后在「输入配对码」下手填容器的 Tailscale 地址（`100.x.x.x:47100`）。不要把 47100 端口直接开放到公网。

**手机主页的「开发者调试」和 `nlk launch` 有什么区别？**

`nlk launch` 启动离线测试世界，适合从电脑同步本地 Mod。手机上的「开发者调试 → 启动 dev 版」打开原版测试应用，供开发者登录后用悬浮控制台调试已发布的 Mod。切换前先用 `nlk stop` 结束电脑启动的游戏。原版应用登录后的控制台连接仍待验证。

## 更多文档

- [AI Agent 使用说明](docs/agents.md) · 也可运行 `nlk guide`；用 `nlk schema --json` 查看当前版本可用的命令
- [用 Docker 运行：MCP 与网页后台](docs/server.md) · [在 Altare 上运行](docs/altare.md) · 远程调试的部署、权限和排错
- [构建与测试](docs/build.md) · 编译 Windows / macOS 工具和 Android APK
- [验证记录](docs/spike-results.md) · 早期原型的测试环境与结果
- [设计文档](docs/design.md) · 架构、实现细节与开发计划
