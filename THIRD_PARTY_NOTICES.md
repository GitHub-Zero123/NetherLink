# 第三方组件

| 组件 | 版本 | 位置 | 许可证 | 用途 |
| --- | --- | --- | --- | --- |
| RmlUi | 6.3 | GUI 构建目录 `_deps/rmlui-src` | MIT（`LICENSE.txt`） | 桌面工作台、Win32 输入、Vulkan 渲染后端 |
| Vulkan Memory Allocator | 随 RmlUi 6.3 | `Backends/RmlUi_Vulkan` | MIT（该目录 `LICENSE.txt`） | Vulkan 显存管理 |
| FreeType | 2.14.1 | GUI 构建目录 `_deps/freetype-src` | FreeType License（`docs/FTL.TXT`） | 字体栅格化 |
| zstd | 1.5.7 | `third_party/zstd`（只含 `lib/` 下的 common、compress、decompress 与公开头文件） | BSD-3-Clause（`third_party/zstd/LICENSE`；上游同时提供 GPLv2，见 `COPYING`，本项目按 BSD 使用） | Mod 上传流的压缩（PC 的 daemon 压缩、手机的 agent 解压） |
| ZXing core | 3.5.3 | Maven `com.google.zxing:core`，编译进 APK 的 `assets/scanner/classes.dex`（扫码配对） | Apache-2.0（`third_party/licenses/Apache-2.0.txt`） | 解码配对二维码 |
| asio、nlohmann/json 等 | 见 MCDevLink | `external/MCDevLink/third_party` | 见 `external/MCDevLink/THIRD_PARTY_NOTICES.md` | 网络与 JSON，与 MCDevLink 共用同一份 |

Portions of this software are copyright © 2025 The FreeType Project (www.freetype.org). All rights reserved.

zstd 取自官方发布包 `zstd-1.5.7.tar.gz`（https://github.com/facebook/zstd/releases/tag/v1.5.7），
SHA-256 `eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3`，源码未做修改。
