# Windows 本地安卓运行时 Spike 记录

对应分支：`spike/windows-android-runtime`  
实验脚本：[tools/spike/win_runtime/win_runtime.py](../tools/spike/win_runtime/win_runtime.py)

本 Spike 验证在 Windows 上脱离真机、脱离 Android Studio、以**完全无头（Headless）、WHPX + 硬件 GPU（`gfxstream`）+ `libndk_translation` + 快照秒启**运行网易《我的世界测试版》（`com.netease.mctest` `3.10.100.301421`）并零人工接入 `nlk` 的可行性，同时实测镜像与宿主机体积分布，为路线一（< 750 MB 独立单体运行时）提供字节级预算依据。

## 1. 测试环境

- **OS / 虚拟化**：Windows 11 x64，`WHPX(10.0.26300)` 可用
- **GPU**：Intel(R) Arc(TM) B390 GPU（Vulkan 1.4.335，宿主机 `gfxstream` 硬件加速）
- **Guest 镜像**：Android 15（API 35）`google_apis/x86_64`，`ro.product.cpu.abilist=x86_64,arm64-v8a`，`ro.dalvik.vm.native.bridge=libndk_translation.so`
- **游戏包**：`com.netease.mctest` `3.10.100.301421`（versionCode `840301421`，29 个 ARM64 `.so` 共 337.1 MB，其中 `libminecraftpe.so` 297.3 MB）
- **配置隔离**：AVD、快照、日志与 `NLK_HOME` 全部隔离在 `local/win-runtime/`，端口 `emulator-5580` 与 `nl+tcp://127.0.0.1:47199`（经 `adb reverse` 直连）

## 2. 关键实测结论

### 2.1 WSL2 方案核查（排除零改内核路径）

实测本机默认 WSL2 内核 `6.6.114.1-microsoft-standard-WSL2`：
- `# CONFIG_ANDROID_BINDER_IPC is not set`（缺少 Android Binder 内核支持）
- `/dev/binder*`、`/dev/dri*` 均不存在

结论：在不替换用户全局 `.wslconfig` 自定义内核的前提下，无法直接用标准 WSL2 运行 Redroid/Waydroid。Windows 上免侵入的最优虚拟化底座仍是 **WHPX**。

### 2.2 无头（`-no-window`）+ 硬件 GPU + 快照秒启实测

实例规格：`1280×720` 横屏（240 dpi）、4 vCPU、4 GiB RAM、`-accel auto -gpu host -no-window -no-boot-anim -no-audio`。

| 指标 | 旧基线（`hw.gpu.enabled=no` 1080×2400） | 本次无头原型（`-gpu host` 1280×720） | 说明 |
| --- | --- | --- | --- |
| 首次冷启动（含 DEX 优化） | — | **53.63 s** | 仅初始化一次 |
| 二次冷启动 | — | **17.7–20.8 s** | 未加载快照 |
| 保存 `nl_ready` 快照 | — | **3.17 s** | 已授权、已确认 dev 运行时、已配置连接 |
| **快照无头恢复至 `nlk` 在线** | — | **5.73 s**（resume 5.19 s） | 零弹窗、零配对、零点击 |
| `nlk launch`（首次新建世界） | — | **68.0–68.7 s** | `phase=in_world`，`world_epoch=1` |
| **客户端 `nlk exec` 往返** | 200–900 ms | **65–79 ms**（`queued_ms=15 ms`） | 提速约 4–10× |
| **服务端 `nlk exec` 往返** | 200–900 ms | **57–88 ms**（`queued_ms=50 ms`） | 提速约 4–10× |
| **客户端 tick 频率** | ~15 tick/s | **35.25 Hz** | 3s 实测 111 次 `on_tick_update` |
| **服务端 TPS** | — | **31.11 TPS** | 满速运行（网易基岩版服务端 30 TPS） |
| **无头 `nlk shot`（1280×720 PNG）** | 需真实可见窗口 | **116–136 ms** | 173 KB，217 采样色，已人工目视确认为完整 3D 画面 |
| `nlk stop` | — | **174 ms** | `phase=exited` |
| 游戏进程 RSS | — | **2.80 GiB**（`dev.netherlink:game`） | 建议 guest 内存 ≥ 4 GiB |

> **关键突破**：在手机真机上受限于 Android 虚拟屏权限，游戏无法息屏/离屏运行（见 [spike-results.md #13](spike-results.md)）；在 Windows 无头运行时中，`SurfaceFlinger`（`EMU_display_0` 1280×720）+ `gfxstream`（宿主机 Intel Arc B390 Vulkan）在 `-no-window` 下正常合成并渲染完整 3D 画面，彻底解除了“前台亮屏占用屏幕”的限制。

## 3. 镜像与二进制体积审计（路线一 < 750 MB 预算验证）

### 3.1 `libndk_translation` 实际体积：**5.42 MB**（23 个文件）

远小于常见的 30–40 MB 估算：
- 核心翻译引擎：`/system/lib64/libndk_translation.so`（**3.44 MB**）
- 图形代理 Thunk：`libndk_translation_proxy_libvulkan.so`（0.79 MB）、`libEGL.so`（0.45 MB）、`libGLESv1/v2/v3`（共 0.22 MB）
- 系统库代理与入口：`libc`/`libandroid`/`libOpenSLES`/`libaaudio` 等 17 个 proxy（共 0.44 MB）+ `binfmt_misc_arm64` runner（0.08 MB）
- **总计：5,548 KB（5.42 MB）**

### 3.2 官方 3.41 GB `system.img` 拆解

`system.img` 为 GPT + Android `super` 动态分区，内部逻辑分区实测如下：

| 分区 | 分区大小 | 实际占用 | 文件系统 | 是否需要 |
| --- | --- | --- | --- | --- |
| `product` | **2,045.5 MB** | 1.9 GB | ext4（未压缩） | **可整体裁剪**（全是 GMS/Velvet/Photos/Gmail/YouTube/Maps 等 Google 套件） |
| `system` | 952.4 MB | 872 MB | ext4（未压缩） | 核心，可继续裁掉非必要 `/system/fonts`（83 MB）与系统 App（100 MB） |
| `system_ext` | 211.4 MB | 207 MB | ext4（未压缩） | 精简保留 |
| `vendor` | 108.9 MB | 106 MB | ext4（未压缩） | 保留（virtio/gfxstream HAL） |
| `system_dlkm` | 6.9 MB | ~7 MB | erofs | 保留 |

### 3.3 宿主机核心二进制体积

| 组件 | 体积 | 说明 |
| --- | --- | --- |
| `qemu-system-x86_64-headless.exe` | 54.6 MB | 无头 VMM（后续换 `crosvm` 还可更小） |
| `libgfxstream_backend.dll` + 共享库 | 26.0 MB | GPU 渲染透传 |
| ANGLE（`libGLESv2`/`libEGL`/`d3dcompiler_47`） | 17.1 MB | 仅 `-gpu angle_indirect` 时需要 |
| `kernel-ranchu` + `ramdisk.img` | 21.5 MB | Guest 内核与 initramfs |

### 3.4 路线一独立单体体积估算（基于上述实测）

- 裁剪后 AOSP（去掉 `product` + 精简冗余系统 App/字体，约 850–950 MB 未压缩）经 **EROFS（LZ4HC/zstd）压缩**：**~420–480 MB**
- 内核 + ramdisk：**21.5 MB**
- 宿主机无头 VMM + `gfxstream` + ANGLE：**~80–100 MB**
- `libndk_translation`（首次初始化由用户侧从官方源提取，不随开源包再分发）：**5.4 MB**
- **合计：~530–610 MB**，稳定落在 1 GB 预算以内。

## 4. 下一步演进建议

1. **短期（即可接入 `nlk`）**：把 `win_runtime.py` 的生命周期能力下沉为 `nlk` 可选本地后端（或独立脚本），支持 `--headless` / `--window` 切换；对于已有 Android SDK 的开发者，无需额外下载即可获得 5.7 秒秒启、30 TPS 满速、无头截图的本地安卓调试环境。
2. **中期（摆脱 `adb reverse` 与大体积同步）**：复用 [design.md §5](design.md) 的 `ITransport` 抽象，新增 `VsockTransport`（`nl+vsock://`）直连 guest，并利用 `virtio-fs` 只读共享宿主机上的 2.5 GiB dev APK，免去 73 秒安装与双份磁盘占用。
3. **长期（< 600 MB 独立分发版）**：基于 `crosvm`（Windows WHPX）+ 自构建裁剪 EROFS AOSP 镜像 + 用户侧拉取 `libndk_translation` 完成彻底独立封装。
