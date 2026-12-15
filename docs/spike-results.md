# M0 验证结果

对应 [design.md §12](design.md)。每项写明：日期、机型与系统版本、dev 版本号、做法、结论、证据文件。

| # | 问题 | 状态 | 结论 |
| --- | --- | --- | --- |
| 1 | dev libmc.so 在自建宿主中能否离线直接进入指定世界（`dev_config.cppconfig` 或启动参数） | 待验证 | |
| 2 | MCDevLink 放进同一 App 的 `:agent` 进程、连接自建宿主的 `:game`（同 uid、不同进程）是否稳定 | 待验证 | 已知：单独编译、本机连接游戏 APK 是稳定的 |
| 3 | 加载 libmc.so 前 `Os.setenv`，游戏内 Python 2 的 `os.getenv` 能否读到 | 待验证 | |
| 4 | 待命页在前台时启动 `:game` 是否不受限；`setShowWhenLocked` 锁屏表现 | 待验证 | |
| 5 | PixelCopy 在 `:game` 中抓 dev 版 Surface 的效果 | 待验证 | |
| 6 | Safaia 除日志（协议 4）外是否有执行或重载类消息 → 执行通道选 A 还是 B | 待验证 | 工具：`nl_spike_safaia_capture` |
| 7 | （限时）PC 直连不稳定的原因 | 待验证 | 工具：`nl_spike_safaia_capture` + Wireshark + ping |
| 8 | 原地加载已安装的 `com.netease.mctest`：`createPackageContext` 能否拿到代码和资源；从另一个包的 `nativeLibraryDir` 加载 `libminecraftpe.so` 是否被 linker namespace 拦截 | 待验证 | 参考包：`local/apk/dev_launcher_3.10.100.301421.apk`（本机，不入库） |

## 记录

<!-- 按下面的格式追加：

### #6 Safaia 消息类型（2026-12-xx）

- 设备：xxx，Android xx；dev 版本：x.x.x
- 做法：……
- 结果：frames_by_protocol = {...}
- 结论：……
- 证据：captures/xxx.jsonl
-->
