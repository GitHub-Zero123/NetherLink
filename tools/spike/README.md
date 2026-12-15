# M0 验证工具

这些工具只用来回答 [设计文档 §12](../../docs/design.md) 的问题，不属于产品。结果记录到 [docs/spike-results.md](../../docs/spike-results.md)。

## nl_spike_safaia_capture

把 dev 版游戏通过 Safaia 发来的所有事件写成 JSONL，结束时在 stdout 打印摘要（会话、断开次数、按 protocol_id 统计的帧数）。

| 验证项 | 怎么用 |
| --- | --- |
| §12-2 手机本机连接是否稳定 | 在手机上运行，长时间挂着（例如 `--duration 3600`），看摘要里的 `disconnects` 和每个会话的时间 |
| §12-6 Safaia 除日志外还有哪些消息 | 看摘要的 `frames_by_protocol`，以及 JSONL 中 `kind:"frame"` 的原始载荷；可以在 stdin 输入 `send <protocol_id> <text>` 试探游戏的反应 |
| §12.1 直连不稳定的原因 | 在 PC 上运行，用 `--bind <PC局域网IP>:0 --advertise <PC局域网IP> --target <手机IP>`；同时开着 Wireshark 和持续 ping，用 JSONL 里的 `t`（Unix 毫秒）对齐时间 |

### 构建

```powershell
cmake --preset android-arm64-release
cmake --build --preset android-arm64-release
# 产物：build/android-arm64-release/tools/spike/nl_spike_safaia_capture

cmake --preset x64-msvc-debug
cmake --build --preset x64-msvc-debug
# 产物：build/x64-msvc-debug/tools/spike/nl_spike_safaia_capture.exe
```

### 在手机上运行

不使用 ADB 时，可以在 Termux 里运行：把可执行文件复制到 Termux 的 home 目录，执行 `chmod +x` 后启动 dev 版游戏，再运行：

```sh
./nl_spike_safaia_capture --duration 600 --out capture.jsonl
```

默认配置（监听 `127.0.0.1:0`，向本机所有 IPv4 发送 discovery）与之前实测稳定时一致，不要改动。

### 参数

```text
--bind <addr[:port]>     TCP 监听端点（默认 127.0.0.1:0）
--advertise <addr>       告诉游戏回连的地址（默认 127.0.0.1）
--target <addr>          discovery 目标 IPv4，可重复（默认：本机所有 IPv4）
--pid <pid>              仅 Windows：只探测该 Minecraft 进程占用的端口
--idle-timeout <ms>      覆盖 MCDevLink 的空闲超时（默认 10000）
--duration <seconds>     运行时长（默认直到 Ctrl+C 或输入 quit）
--out <file.jsonl>       事件记录文件
--quiet                  不在 stderr 回显游戏日志
```

注意：心跳和握手帧由 MCDevLink 内部处理，不会出现在记录里。
