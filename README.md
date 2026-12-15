# NetherLink

游戏在安卓手机上运行，PC 上的 AI Agent（Claude Code、Codex 等）通过 `nlk` 命令行驱动它：唤起游戏、同步 Mod、在客户端或服务端执行 Python、读日志、截图。

与 MCDK 是同级项目：MCDK 负责 PC 侧，NetherLink 负责安卓侧，两者互不依赖。设计见 [docs/design.md](docs/design.md)，给 agent 的说明见 [docs/agents.md](docs/agents.md)。

## 当前状态：M0

| 部分 | 状态 |
| --- | --- |
| CMake 骨架（MSVC / clang-cl / Android arm64 预设），MCDevLink submodule | 完成 |
| `nl_common`：稳定错误码、`Result<T>`、字节与 UTF-8 工具 | 完成 |
| `nl_proto`：长度前缀 JSON 帧、多路复用帧、JSON-RPC 2.0 解析与错误映射 | 完成 |
| `nl_link`：端点 URI、TCP 传输、mux 会话（心跳、RTT）、对称 JSON-RPC、握手，远程中转占位（返回 `transport_not_available`） | 完成；Noise 与配对在 M1 第 4 步 |
| `nlk`：命令表、`--json` 输出契约、退出码、`version` / `schema` / `guide` / `help` | 完成；其余命令声明为 planned |
| `nl_spike_safaia_capture`：Safaia 抓包验证工具（Windows / Android） | 完成，见 [tools/spike](tools/spike/README.md) |
| 安卓宿主 App：`:game` 原地加载 dev 版（薄子类）、跳过网易 SDK 离线进世界、启动证据记录 | 完成（模拟器），待真机验证 |
| 进程生命周期与保活：游戏绑定 agent、agent 崩溃后会话不断、游戏退出原因、开机自启；正式界面（首次向导、主页、诊断） | 完成（模拟器），待真机验证 |
| 游戏内运行时 `_netherlink`：结构化双端 `py.exec`，跨世界存活 | 完成（模拟器） |
| `:agent` 前台服务 + `RuntimeHub`：接入运行时、负责启动游戏 | 完成（模拟器） |
| PC ↔ agent 局域网链路：设备拨号与重连（`PcLink`）、PC 侧 `DeviceHub`、`game.exec` / `game.ping` / `agent.status`；开发工具 `nl_link_console` | 完成（模拟器）；`nlk daemon` 与命令接入是下一步 |

## 构建

需要 VS 2022 或更新版本（MSVC）、CMake 3.24+、Ninja；Android 需要 NDK r27+，并设置 `ANDROID_NDK_HOME`。

```powershell
git submodule update --init
# 在 "x64 Native Tools" 命令行或执行 vcvars64.bat 之后：
cmake --preset x64-msvc-debug
cmake --build --preset x64-msvc-debug
ctest --preset x64-msvc-debug

cmake --preset android-arm64-release
cmake --build --preset android-arm64-release
```

```powershell
.\build\x64-msvc-debug\src\host\cli\nlk.exe schema --json
```

Android 宿主（JDK 17，Android SDK 35；Gradle 8.11.1 + AGP 8.7.3）：

```powershell
cd android
.\gradlew.bat assembleDebug
# 产物：android/app/build/outputs/apk/debug/app-debug.apk
```

手机上需要预先安装 dev 版（`com.netease.mctest`，目前适配 3.10.100.301421）。验证步骤见 [docs/spike-results.md](docs/spike-results.md)。
