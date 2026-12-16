# NetherLink 游戏自动化

适用于自己设备上的离线 Mod 测试。需要同时更新 APK 与 CLI，升级后重新启动测试世界。不要把游戏控制端口暴露到公网。运行时不需要 ADB、Root 或系统无障碍服务。

## 先看状态，再决定动作

```powershell
nlk observe --shot --json
nlk ui list --json
nlk ui tree --limit 12 --json
nlk ui tree --all --offset 12 --limit 12 --json
nlk ui inspect --path QuZero_MainUI_main/panel/button --json
nlk ui find --text "主线关卡" --json
```

- `observe` 返回世界、玩家位置（脚底）、视角（俯仰、偏航）、维度、生命值、输入向量、游戏模式、画布尺寸、屏幕栈和动作忙碌状态。部分字段在特定版本取不到时为 null。
- `ui list` 从底到顶列出引擎 UI，默认分析栈顶。`--screen` 指定完整名称；读操作可查询栈内屏幕，**输入只允许匹配栈顶**。加载或切换时栈可能短暂为空。
- `tree` 默认列交互控件，`--all` 包括布局和标签；`--depth` 从 0 开始。输出是按控件路径展开的列表，不是 Android 系统控件树。返回 `count` 和 `next`，用 `--offset` 继续。最多遍历 3000 个节点、36 层，列表上限 100 项，单页控件约 8 KiB。树不完整时拒绝按控件点击。
- `--path` 是完整路径或按 / 分隔的唯一后缀；`--text` 优先精确，否则不区分大小写的子串匹配。标签会归到所属按钮；不读取输入框内容。默认跳过隐藏分支和中心在滚动视口外的按钮；不能保证没有遮挡、按钮可用或自绘界面有节点。
- `box` 为画布坐标 [左, 上, 宽, 高]，`center` 为中心点。`input tap/hold` 默认整幅游戏画面比例（0–1）；`--unit ui` 使用画布单位；`--unit px` 使用原始像素而非缩略图像素。截取局部时要算回全图位置。

## 输入

```powershell
nlk input tap 0.5 0.3
nlk input hold 65 37 --unit ui --duration 450
nlk input swipe 0.7 0.6 0.3 0.6 --duration 450
nlk input key inventory --observe
nlk ui wait --screen crafting_pocket.inventory_screen_pocket --timeout 5
nlk input back
nlk input look -5 35
nlk input move forward --duration 400 --observe
nlk input jump
nlk input walk_to 2 3 --observe
```

按需选用，示例中的目标是测试服里的实际坐标，不是通用安全位置。键名按玩家绑定、键枚举或数字码解析。back 只尝试关闭上层界面，不退出基础游戏界面。方向为 forward/back/left/right；look 是绝对角度（pitch ±90，yaw ±180）。walk_to 按当前朝向计算移动向量，直线走向绝对 X、Z；仅用于平地，起点距离不超过 16 格，水平距离 ≤0.65 格时放开，1.5 秒无进展时停止。没有寻路、绕障或避险，惯性可能改变最终位置。

## 一次执行多步

把以下 JSON 存为 UTF-8 文件，执行 `nlk act -f steps.json --observe --shot --json`。支持数组、仅含 actions 的对象、`-f -` 或 `--actions` 内联 JSON。例子需要已加载 QuPvz 且初始菜单关闭。

```json
[
  {"type":"wait_ui","path":"QuZero_MainUI_main/panel/button"},
  {"type":"click","path":"QuZero_MainUI_main/panel/button"},
  {"type":"wait_ui","text":"主线关卡"},
  {"type":"click","text":"主线关卡"},
  {"type":"wait_ui","text":"前院关卡"}
]
```

仓库还提供 [七步 QuPvz 选关示例](../tools/dev/scenarios/qupvz-levels.json)：`nlk act -f tools/dev/scenarios/qupvz-levels.json --observe --shot --json`。不会进入第一关。验证目标靠 wait_ui，不是点击回执；同一个 HUD 内可切换多页，不能仅凭 screen 判断是否成功。

| type | 参数 |
| --- | --- |
| click / wait_ui | path 和/或 text。所有步骤可加 screen，wait_ui 也可仅等待指定屏幕 |
| tap / hold | x、y，选填 unit（relative、ui、px）；hold 可加 duration_ms |
| swipe | x、y、to_x、to_y，均为整屏比例；可加 second: [x,y,to_x,to_y] 同时滑动第二指；duration_ms 16–3000，默认 300 |
| key / move | key 字符串或 direction 方向，可加 duration_ms |
| jump / back | 无额外参数 |
| look / walk_to | pitch、yaw 或 x、z |
| wait | duration_ms，非阻塞等待 |

时长单位毫秒，除滑动外为 1–5000。一次 1–32 步、最多 64 KiB，总超时 `--timeout` 默认 10 秒，上限 60 秒。不插入任意 Python；结构验证在动作前完成，动态条件在执行时检查。一次只运行一组输入，期间可观察或用 `nlk act --cancel` 中止。失败看 `data.completed`、`data.index`（从 0 起）和 `data.error`。已执行的操作不会回滚，超时后先重新观察，不要盲目重试。`--shot` 的截图在动作之后独立采集，失败看 `shot_error`，不自动重放动作。

## 实现与边界

参考本地 ModSDK 的点击任务、UI 控件枚举和 VoxelDirective 的分帧定位、按键绑定与移动控制。CLI 发送结构化 `game.automation` RPC，游戏 Python 主线程按 tick 推进。点击前连续两帧检查目标位置，优先使用引擎的画布点击接口，缺失时才使用像素接口（两者按下/松开的取值相反）。滑动由游戏进程向有焦点的 Activity 分发 MotionEvent，按帧插值并等待结果。断链、取消、离开世界时请求释放输入；游戏线程被系统暂停时需等恢复执行。保持游戏前台，避免同时人工触摸、重载或切换存档。

## 验收记录（2026-12-16）

- SDK 参考版本 3.10.100.299889。实际设备为独立 Android 15 x86_64 模拟器，ARM64 转译，游戏测试版 3.10.100.301421；不代表所有安卓机型。游戏内自动化不走 ADB，安装、启动测试环境和对照截图用到了 ADB。
- QuPvz 测试：七步选关脚本完成；滑动前第 7 关不在视口，拒绝点击，滑动后按控件路径等待成功。点击第一关、分步推进对话、读取阳光标签（100）并退出关卡。背包键、返回、移动、跳跃、视角、短距离行走和双指滑动均有实际反馈。
- 取消动作、超时和重启隔离 daemon 后，重新观察时输入向量均恢复为零；并发第二个写动作被拒绝。自动化单测可单独运行 `python -B tests/automation_tests.py`。
- **未通过的部分**：切换模拟器到宿主 GPU 后普通世界地形恢复；第一关自定义维度 19598 仍为蓝色背景，系统截图与游戏截图一致。两端查询 (26, 0, 19) 均有方块。选卡并点击后未观察到阳光扣除，不能据此认定种植成功或确定是 Mod、引擎还是模拟器的问题。
