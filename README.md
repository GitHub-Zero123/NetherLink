<h1 align="center">
  <img src="docs/assets/netherlink.webp" width="100%" alt="NetherLink">
</h1>

<p align="center">
  <strong>在电脑上写 Mod，在安卓版《我的世界》里调试。</strong>
</p>

<p align="center">
  <a href="#快速上手">快速上手</a> ·
  <a href="#第一次调试">第一次调试</a> ·
  <a href="#常见问题">常见问题</a> ·
  <a href="docs/build.md">从源码构建</a>
</p>

NetherLink 把 Windows 终端连到网易《我的世界》的安卓开发版。你可以在游戏运行时，分别向**客户端**和**服务端**发送 Python 代码。返回值、打印输出和异常堆栈都以 JSON 返回，方便你直接查看，也方便 Codex、Claude Code 等 AI 助手分析。

比如，玩家明明进了世界，服务端却没触发预期事件。你可以当场对比两端的世界 ID、查看服务端的玩家列表，不必为了加一句 `print` 重启游戏。

> [!NOTE]
> **开发预览版** · 已在 Android 15 模拟器上验证离线进世界和双端 Python 调试，真机仍待验证。当前使用 `nl_link_console` 连接，正式的 `nlk` 配对、Mod 同步和热重载还未开放。

## 快速上手

### 1. 准备游戏和工具

| 你需要 | 要求 |
| --- | --- |
| 电脑 | Windows x64，运行 `nl_link_console.exe` |
| 安卓设备 | Android 11 或更高版本，支持 `arm64-v8a`。没有手机也可以用支持 ARM64 转译的 Android 模拟器 |
| 游戏 | 在安卓端预装网易《我的世界测试版》**3.10.100.301421**（`com.netease.mctest`） |
| NetherLink | 在同一台安卓设备安装 `app-debug.apk`。两个工具都可以[从源码构建](docs/build.md) |

NetherLink 不包含游戏本体，也不会下载或修改已安装的游戏。打开安卓端，按向导确认游戏版本、设置后台运行权限，停在「连接电脑」这一步。

### 2. 连接电脑

在 `nl_link_console.exe` 所在目录打开 PowerShell。按设备类型选择一种方式，运行后保持窗口打开。

**本机 Android Studio 模拟器** · 安卓端的电脑地址填 `10.0.2.2:47100`。

```powershell
.\nl_link_console.exe
```

**同一局域网内的手机** · 地址填电脑的局域网 IPv4 地址加端口，例如 `192.168.1.10:47100`。

```powershell
.\nl_link_console.exe --listen nl+tcp://0.0.0.0:47100
```

在安卓端展开「手动输入地址和连接码」，填入对应的地址和终端里 `token` 后面的连接码。点击「连接」，看到终端输出 `device_online` 后，点击「完成」。

> [!WARNING]
> 当前调试连接尚未加密。只在可信的专用网络中使用，不要公开连接码或把端口转发到公网。

### 3. 进入测试世界

在 NetherLink 主页点击「启动游戏」。首次启动会创建离线世界 **NetherLink Test**，之后会进入同一个存档。等游戏画面出现后，就可以在电脑上调试了。

## 第一次调试

回到刚才的控制台，粘贴下面这行并按回车。看到 `result.in_world` 为 `true`，说明游戏已进入世界。

```json
{"method":"game.ping"}
```

接下来对比两端看到的世界 ID。将下面的请求**逐行**粘贴到控制台，前两行分别导入两端的 ModSDK，后两行调用同一个接口。

```jsonl
{"method":"game.exec","params":{"side":"client","code":"import mod.client.extraClientApi as c"}}
{"method":"game.exec","params":{"side":"server","code":"import mod.server.extraServerApi as s"}}
{"method":"game.exec","params":{"side":"client","code":"c.GetLevelId()"}}
{"method":"game.exec","params":{"side":"server","code":"s.GetLevelId()"}}
```

后两次返回的 `result.value` 都应该是 `"netherlink_test"`。接着试试列出服务端的在线玩家：

```json
{"method":"game.exec","params":{"side":"server","code":"s.GetPlayerList()"}}
```

同一次游戏会话中，每一端都会记住自己导入的模块，所以这里可以直接用上一步的 `s`。表达式会直接返回值；执行多条语句时，把想取回的值赋给 `_result`。

- **看输出**：`result.stdout` 和 `result.stderr` 记录脚本的输出。
- **查异常**：如果 `result.ok` 为 `false`，查看 `result.exception.traceback`。最外层的 `ok` 只表示请求是否成功。

## 常见问题

**没有安卓手机，可以只用电脑吗？**

可以。已验证的环境是 Android Studio 的 Android 15（API 35）Google APIs x86_64 模拟器，镜像支持 ARM64 转译。游戏仍运行在安卓环境里，不需要安装 PC 版或 MCDK。

**向导提示扫码，为什么电脑没有二维码？**

当前控制台使用手动连接。默认等待设备 120 秒，如果看到 `no_device`，重新运行命令并使用新连接码。真机还要确认手机能访问电脑，且 Windows 防火墙允许该程序在专用网络中通信。

**电脑已连接，为什么还不能执行代码？**

`device_online` 只表示安卓端已连接。遇到 `game_not_running`，先启动游戏并等待引擎加载；遇到 `game_world_not_ready`，等进入世界后再执行服务端代码。

## 更多文档

- [构建与测试](docs/build.md) · 编译 Windows 工具和 Android APK
- [AI Agent 使用说明](docs/agents.md) · 面向 Codex、Claude Code 等工具的 `nlk` 命令约定，以当前版本的 `available` 为准
- [验证记录](docs/spike-results.md) · 测试环境、已验证的行为和限制
- [设计文档](docs/design.md) · 架构和开发计划
