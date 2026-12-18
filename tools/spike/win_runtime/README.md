# Windows 本地安卓运行时 Spike（`win_runtime`）

用于验证在 Windows 上通过 **WHPX + x86_64 AOSP + `libndk_translation` + `gfxstream`/ANGLE** 无头（Headless）、免配对、快照秒启地运行网易《我的世界测试版》（`com.netease.mctest`），并无缝接入 `nlk` 工作流。

所有状态、AVD、快照、日志与隔离的 `NLK_HOME` 均放在 `local/win-runtime/` 下，不触碰用户原有 AVD 和 `%LOCALAPPDATA%\NetherLink`。

## 前置条件

- Windows 开启 WHPX（可用 `emulator-check.exe accel` 确认）
- 本地 Android SDK（含 `emulator`、`platform-tools`、`system-images\android-35\google_apis\x86_64`）
- 已构建 `nlk.exe` 与 `app-debug.apk`
- `local/apk/` 下存在 `dev_launcher_*.apk`

## 用法

```powershell
# 1. 初始化：创建隔离的 1280x720 横屏无头实例、安装 APK、零人工连接 nlk daemon、采集镜像审计并保存快照
python tools/spike/win_runtime/win_runtime.py init --gpu host

# 2. 从快照秒级恢复（默认无头模式，加 --window 可弹窗观察）
python tools/spike/win_runtime/win_runtime.py up

# 3. 端到端冒烟：launch -> 双端 exec -> 采样 TPS -> shot 截图校验非黑屏 -> stop
python tools/spike/win_runtime/win_runtime.py smoke

# 4. 停止运行时与隔离 daemon
python tools/spike/win_runtime/win_runtime.py down
```
