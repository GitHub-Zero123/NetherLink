# NetherLink · macOS CLI（测试版）

Mac 运行命令行工具和本地后台服务，游戏与 NetherLink APK 仍在 Android 手机上运行。两端复用现有协议。Mac 包不附带 Android APK；手机安装同版本的正式签名 APK，已安装的 0.1.1 无需重装。请只在可信局域网调试，配对后电脑可以执行游戏脚本，不要公开端口、配对码或二维码。

## 在 Mac 上开始

- 目标系统 macOS 14 或更高。Apple Silicon 选择 `macos-arm64`，Intel 选择 `macos-x86_64`。可用 `uname -m` 查看当前终端的架构。
- 目前提供开发测试构建，未经 Apple Developer ID 签名及公证。优先使用从可信源码构建的程序。若系统拦截下载的二进制，请改用源码构建，不要全局关闭系统安全检查。
- zip 里的文件直接在根目录。访达双击解压会自动建一个同名文件夹；在终端里请指定目录，例如 `unzip NetherLink-<版本>-macos-arm64.zip -d NetherLink`，再进入该目录使用 `./nlk`。若要供其他项目或 AI 助手使用，可将它安装到自己的 PATH 中（保留文件名 `nlk`）。脚本和工作目录有空格时使用双引号。

```sh
./nlk version
./nlk pair
# 手机上操作完成后
./nlk wait device --timeout 300
./nlk devices
./nlk launch --reuse
./nlk observe --shot --json
```

**配对不是弹窗。** 普通交互终端在 stderr 显示二维码、地址和六位码，命令返回 10 表示等待用户操作，不是故障。打开手机上的 NetherLink 扫码，或点「输入配对码」。终端太窄、设置了 `NO_COLOR`、重定向输出或使用 `--json` 时，使用数字码；JSON 结果见 `data.code` 和 `data.address`，不要分享含一次性令牌的 `data.uri`。配对有效期 5 分钟，超时后重新运行一次。

手机未发现电脑时，检查是否在同一局域网、防火墙是否允许 nlk 接收入站连接，或在手机手填 Mac 的局域网 IPv4 与端口（默认 47100）。`10.0.2.2` 是 Android 模拟器的宿主地址，不是普通真机用的地址。多网卡时可在启动前用 `NLK_LISTEN` 指定网卡，如 `NLK_LISTEN=nl+tcp://192.168.1.23:47100 ./nlk daemon start`（换成实际 IP；改变监听设置前先停止旧 daemon）。

### USB 调试（可选）

```sh
export ANDROID_HOME="$HOME/Library/Android/sdk"
export PATH="$ANDROID_HOME/platform-tools:$PATH"
adb devices
./nlk pair --usb --serial '设备序列号'
./nlk usb status
./nlk usb off
```

ADB 按 `NLK_ADB`、PATH、`ANDROID_HOME` / `ANDROID_SDK_ROOT`、`~/Library/Android/sdk/platform-tools/adb` 的顺序查找。自定义路径请用绝对路径并确认有执行权限。如已安装 Homebrew 版 adb，确保启动 nlk 的终端或 IDE 可以在 PATH 中找到它。不使用 USB 时不需要 Android SDK。

### 桌面工作台（实验性）

源码里有 `NetherLink.app`，构建方法见[从源码构建](build.md#macos-桌面工作台未在真机验证)。它还没有在真正的 Mac 上运行过，发布包里也不包含；遇到问题请改用命令行。

### 目录和排查

- 默认数据目录 `~/Library/Application Support/NetherLink`，可用 `NLK_HOME` 覆盖。配对凭据和 daemon 控制信息属于当前用户，不要提交到仓库。
- 使用 `./nlk daemon status` 查看是否运行，`./nlk daemon stop` 停止服务。排查自启动故障时可在单独终端前台运行 `./nlk daemon run`。
- 工程配置和命令行中的相对路径用 `./mods/MyMod`；不要直接使用 Windows 盘符或反斜杠。先用 `./nlk sync "./mods/MyMod" --dry-run` 检查文件和目标存档。
- `./nlk guide` 查看完整使用说明；游戏自动化示例见包内 `docs/automation.md`。游戏和截图都在安卓设备端完成，无需给 Mac 授予屏幕录制或辅助功能权限。
