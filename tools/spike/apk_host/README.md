# Win64 上直接跑 ARM64 APK 原生代码

独立实验，不接入发布包或 `nlk`。Windows x64 上的 C++ 宿主可用 Dynarmic 进入本地 APK 的离线测试世界，
支持可调整大小的 Win32 窗口和离屏两种渲染。窗口模式将实体键鼠映射为 GameActivity 输入。
只传入可信的本地 APK。宿主不转发 Android 系统调用，不启动 AVD、ADB、JVM 或 ART，
不修改源 APK，不向其他进程注入代码。它不是针对恶意 APK 的安全沙箱。

## 推荐：Win64 C++ 宿主

在仓库根目录、x64 MSVC 开发者 PowerShell 中运行。需要 Ninja、Git、CMake、curl、tar 和仓库的
`third_party/freetype`、`third_party/SDL`、`external/MCDevLink` 子模块。构建自动运行 C++ ZIP / 文件系统测试。
**无需安装 Windows Python、Unicorn 或 Java**，也不需要启动 Android 模拟器。

```powershell
$work = (New-Item -ItemType Directory -Force .tmp/apk-host/dyn-check).FullName
$env:TEMP = $env:TMP = $work
.\tools\spike\apk_host\win64\dynarmic\build.ps1
$exe = "$work/host/nl_apk_host.exe"
$apk = 'local/apk/dev_launcher_3.10.100.301421.apk'
$angle = "$env:ANDROID_HOME/emulator/lib64/gles_angle" # 指向可信的 ANGLE DLL 目录
& $exe engine $apk --activity
& $exe engine $apk --angle $angle --ticks 32 --frame "$work/first.bmp"
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --until-rpc
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --until-hud --frame "$work/world.bmp"
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --until-hud --bench-frames 600
```

- 核心运行目录只放 `nl_apk_host.exe` 和 `nl_guest_dynarmic.dll`。窗口和离屏渲染都需提供
  `libEGL.dll` 和 `libGLESv2.dll`。实测约 6.14 MiB / 18.50 MiB，四文件 ZIP 约 6.85 MiB；
  不含游戏 APK、可选 JIT 缓存、调试文件和许可证材料。这里测的是本机依赖，不是可公开分发的安装包。
- `smoke APK` 验证无 DEX 软件绘制；`engine APK --activity` 验证引擎版本、JNI 注册和工作线程。
  图形模式的 `--ticks N`、`--until-rpc`、`--until-world`、`--until-hud` 互斥。后者依次要求真实回调、
  有效关卡、游戏 HUD 与后续换帧。失败返回非零并输出所停的接口。`--frame` 只新建 BMP，不覆盖。
- APK 解析、重定位、调度、JNI、文件系统、图形和启动状态机均为 C/C++。游戏本身依赖内置解释器：
  离线进世界复用 Android 现有的 `nl_start_world.py` 客端资源，构建时作为数据嵌入；只在游戏内部执行。
  Windows 不运行脚本，也不带解释器或 .pyd。窗口模式是离线实验，不是完整的 Android 环境。
- [Source](win64/dynarmic/host/apk.hpp) 提供只读包资源；通过 `Host::mount` 在启动前替换
  [Storage](win64/dynarmic/host/storage.hpp)，由业务实现目录、文件替换、可用空间、懒加载与 `File::flush`。
  默认写入内存，退出丢弃，不访问真实存档。只用可信 APK 和私有的本机缓存目录。

### 直接打开 Win32 窗口

```powershell
# 沿用上面的 $exe、$apk、$angle、$work。启动到 HUD 后继续运行，关闭窗口即可退出。
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --window

# 性能对照：串行运行，同一 APK 和分辨率，同样向 EGL 请求间隔 0。
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --swap-interval 0 --until-hud --bench-frames 600 --window
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --swap-interval 0 --until-hud --bench-frames 600

# 双 JIT 实验：仅在 HUD 就绪后启用；移除 --until-hud 和 --bench-frames 1200 可不限时运行。
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --swap-interval 0 --window --dual-jit --until-hud --bench-frames 1200

# 可选：不需要 APK 的窗口生命周期测试，需交互式 Windows 桌面。
& "$work/host/nl_apk_host_tests.exe" --window
```

`--window` 直接把真实 HWND 交给 ANGLE 的 `eglCreateWindowSurface`，不是把离屏像素复制到窗口。
不加该参数时仍使用 EGL pbuffer。窗口默认 1280×720，可拖动边框调整大小、最大化及还原。
按 F11 切换当前显示器上的无边框全屏。客户区变化时向 GameActivity 更新表面和内容尺寸；
如果启动器仍按旧尺寸绘制，宿主只对默认帧缓冲的视口和裁剪框做等比缩放，留边居中，菜单坐标做反向映射。
独立的窗口线程负责系统消息，不直接执行客端代码。
标题栏跟随 Windows 应用主题，运行中响应主题切换，高对比度和不支持深色标题栏的系统沿用系统默认样式。
标题栏显示近一秒的换帧速率（包含加载停顿），不代表整段基准成绩。
单用 `--window` 时会进入离线测试世界，直到关闭窗口或遇到尚未支持的客端调用。
加 `--ticks`、`--until-*` 或 `--bench-frames` 时到达目标自动退出，提前关闭视作测试中断。
截图需指定有限目标和未占用的 `--frame` 文件名。基准计时期间请不要最小化窗口。

### 游戏窗口控制

- 进入世界后，在窗口中单击左键捕获鼠标；这一次点击不会攻击。标题栏提示当前是否接管。
- 使用鼠标相对移动转向，左键攻击/挖掘，右键使用，滚轮切换快捷栏。菜单使用绝对坐标。
- WASD 移动、空格跳跃、Shift 潜行，数字键选快捷栏。实际动作取决于游戏内的按键设置。
- Esc 释放鼠标并将按键发给游戏；Alt+Tab、最小化或失去焦点也会释放光标、清空按住的键和鼠标按钮。
  切回窗口后需要重新点击才能接管。只监听前台窗口，不注册系统级键盘钩子。
- E 打开背包、T 打开聊天，点击搜索栏或聊天输入框再输入。标题栏显示 `Editing text` 时使用 Windows 提交的
  Unicode 字符，不把同一次击键再发送给游戏。支持退格、删除、方向键、Home/End 和内部剪贴板；不读取 Windows 剪贴板。
  Esc 先结束文本编辑，按需再按一次退出界面。打开菜单前已接管鼠标时，返回游戏会恢复接管；失焦则取消恢复。
- [文本适配](win64/dynarmic/host/textbox.hpp) 同步文本和 UTF-16 光标位置。进入编辑状态时才给游戏窗口关联输入法，
  宿主不模拟安卓软键盘、多点触控或完整的输入法候选界面。语音播报等非必需通知按无设备处理，未知接口仍会明确报错。
- 当前没有 Android 音频设备。为避免脚步声、方块交互等触发未初始化的播放回调，
  C++ 命令行宿主使用 [SilentPacks](win64/dynarmic/host/silent_packs.hpp) 在只读 APK 视图里
  为资源包提供空音效目录。游戏静音，无振动；不修改原 APK，也不吞掉其他客端异常。

[输入桥](win64/dynarmic/host/input.cpp) 只在客端 UI 线程停靠后投递事件，复用 JNI 事件对象。
鼠标通过 GameActivity 的 MotionEvent 入口传递鼠标来源、工具类型、相对位移、按键掩码和滚轮轴，
不把视角移动模拟成触屏拖拽。窗口线程不等待客端即可解除光标限制。
若进程卡在加载画面，窗口依然可移动、最大化、切换全屏或关闭。

### 帧率测量与优化

`--bench-frames N`（1–2400）仅用于 `--until-hud`。收到有效关卡和 HUD 回调后先预热 90 次真实换帧，
再用宿主单调钟统计连续 N 次成功的 EGL 换帧。仅在计时区间两端等待 GPU，避免只计提交时间。
`fps` 是总帧数除以总时间，`p50_ms` / `p95_ms` / `p99_ms` / `worst_ms` 是帧间隔。
每帧预算分别按 60 Hz 和 80 Hz 计算，`within_60hz_pct` 和 `within_80hz_pct` 是不超过约 16.67 ms 和 12.5 ms 的比例。
`last_half_fps`、`last_half_p95_ms` 和 `last_half_80hz_pct` 单独显示后半程，
便于区分刚进世界时的资源加载和常态帧率，完整样本仍保留所有长帧。
`guest_ms` 和 `wall_ms` 分别为客端时钟和宿主单调钟的经过时间。走时一致不代表世界模拟能按时完成每个 tick。
`jit_ms` 是每帧进入 CPU 运行函数的累计时间（含在 JIT 内完成的短调用）；`exits_per_frame`
统计 CPU 返回宿主的次数，包含调度与导入。计时区间不含启动、存档加载和结束后的截图。
未要求截图时不再额外读回像素。保留游戏自身的像素读回和所有绘制，无插帧。
`surface` 区分窗口和 pbuffer，`swap_ms` 是每帧 CPU 在 `eglSwapBuffers` 内的平均耗时，不包括其余图形调用。
`--swap-interval 0|1` 覆盖游戏的间隔请求，省略则沿用游戏设置。`interval` 是请求值；
显示驱动和桌面合成器也会影响呈现，换帧率不等于屏幕实际显示的不同帧数。

普通 `--window` 模式预热后按连续 600 帧输出 `hud_frames=600`，带分辨率、FPS、P95、P99、最慢帧和
60 / 80 Hz 达标比例。进入菜单、最小化或改变尺寸会重启这组统计；同一场景内的长帧不会剔除。
要测整个过程（包括 UI），使用 `--until-hud --bench-frames 1200`。

- 构建 APK 目录时对文件名建立有序前缀索引，复用已通过 CRC 校验的小资源（最多 257 项，每项不超过 64 KiB）。
  只作用于只读 APK；业务存储和动态文件不缓存。缓存命中仍检查调用方长度限制，返回独立数据。
- 互斥锁无争用路径、线程查询、常规堆分配及部分 GLES 调用不再整套保存/恢复寄存器。
  顶点、绘制、uniform 和缓冲上传使用实时参数及有界的客端读取，复用 ANGLE 暂存区。对应的调用成本现在计入
  `jit_ms`，不能把该值当成纯 ARM 指令时间或直接比较新旧版转译开销。
  无争用互斥锁复用固定槽，按等待位图唤醒原顺序中的首个线程。哈希冲突时使用溢出表；
  锁争用、唤醒 UI 和堆扩容仍由调度器或原分配器处理。常用单精度数学函数直接读取实时 V0/V1，
  信号量通知、部分 JNI 引用操作、视口、裁剪和模板状态设置也可以在 JIT 内处理。
- `NL_BASELINE_PAGES` 默认开启：CMake 在构建目录生成适配固定版本的 x64 编译器源，原始依赖不改动。
  基础编译层仅对整页可读写且操作不跨页的标量数据直接查表，其他情况保留受检回调。
  传 `-DNL_BASELINE_PAGES=OFF` 可关闭本地 Dynarmic 源适配作对照。
- `NL_COUNTED_TRACES` 默认开启：优化层遇到前向条件跳转时，允许在同一代码块内继续翻译最多四次
  顺序执行路径。分支提前退出只扣已执行的指令数，保留线程调度预算。若顺序路径遇到无法翻译的指令，
  只放弃合并，不让可执行的分支也失去优化。可用 `-DNL_COUNTED_TRACES=OFF` 关闭此组优化（含下面的 fastmem）。
  对于能直接链接的跳转，优化层在选定出口后扣除指令预算，直接使用减法标志判断是否耗尽；
  仍检查停止请求，其他出口沿用独立预算检查。前向条件跳转之后还可以跟随已采集的直接 B/BL 目标，
  仍限制最多 4 个检查点及 64 条指令。末尾的条件跳转只在最后一次算术写入的标志位仍有效时复用它，
  不跨越会破坏标志的操作。缓存写入 `trace-v6` 子目录，不混用旧机器码。
  宿主的 `SVC #0` 导入处理后直接接续 PC+4；若需要调度或转入慢路径仍先退出 JIT。
- x64 上为低 35 位地址预留 32 GiB 虚拟空间（按映射提交，解除映射时释放提交量），两端各留 64 KiB 保护区。
  每页用一个字节标记基础层可直接使用的读写页，标记共 8 MiB，代替 64 MiB 页表，空出的寄存器缓存 SP。
  优化层用无符号比较判断 35 位地址上限，避免为右移检查分配临时寄存器。单次使用的有符号 16 位地址偏移
  可并入访存指令，偏移越过边界仍会触发受检回调。
  优化层对符合条件的访存使用 Dynarmic fastmem，保留地址界限和读写权限，不把客端代码页标为宿主可执行。
  使用固定版本的分片独占监视器时，LDXR/STXR 等独占访问也可以走内联路径，保留两路共用的
  预留校验和高地址、保护异常回调。该路径依赖 x64 的比较交换语义，不保证与所有 ARM 弱内存序行为一致。
  高地址不截断；预留失败时回退到原页表。单页复制、填充、查找和比较可直接使用受检指针，跨页仍走通用路径。
- 回收客端堆块时连同分配记录一起复用；已释放的块不会留在用于校验顶点范围的有效分配表中。
  单页短字符串的 `strdup` 使用栈缓冲，长串或跨页时仍由通用路径处理。
- 游戏图形模式下，只在符号确实解析到 `libc++_shared.so` 时，将 NDK 普通锁和递归锁转发给已有
  pthread 调度器，单独处理 `try_lock` 的布尔返回值。定时锁、共享锁和游戏自己定义的符号不替换。
- 加载阶段保留可快进的虚拟时间，确认 HUD 后以当时的客端时间为锚，改用宿主单调钟推进。
  NDK、bionic、输入、等待期限和 ARM 计数器不再按帧数或指令数推算经过时间。全线程等待时只等待实际期限，
  不提前唤醒。调度预算和性能统计仍按指令计数；`ticks` 是 Activity 回调次数，不是世界 TPS。
  此前按每次换帧至少推进 16.67 ms 的帧率数据不能与实时模式直接比较。
- 新编译配置与旧磁盘缓存不兼容，首次运行需要重新生成。开启磁盘缓存时优化代码内存池上限
  从 256 增至 512 MiB，私有代码缓存从 128 增至 192 MiB。这是运行内存预算，不是分发体积。
  图形模式下执行客端指令的线程请求 HighQoS，在混合架构 CPU 上优先选择高性能核心，不更改系统电源计划。
  双路进入 HUD 时，如果宿主自动选择的高性能池有至少 4 个物理核心，则按处理器组和物理核心划成两个
  Windows CPU 集合，同一核心的 SMT 线程不拆开。每组给系统保留至少两个物理核心可选，不独占 CPU；
  不分割用户预设的 CPU 集合。等待短任务时先短暂自旋，较长的等待仍会休眠。

### ANGLE 程序缓存

传入 `--jit-cache DIR` 且驱动支持 `EGL_ANDROID_blob_cache` 时，宿主在 `DIR/angle-v1.bin` 中保存
ANGLE 提供的二进制缓存。只用本机可信目录，不随程序分发。启动时读取，运行时仅访问内存，正常关闭时
才写文件并替换旧缓存。损坏或超出大小限制的文件按未命中处理，缓存数据上限 64 MiB、4096 项。
退出时 `angle_hits` 只统计实际复制的缓存项，`misses`、`writes` 是回调次数，`cache_ok` 表示保存是否成功。
若要重新编译，可改用空的缓存目录。

同一版、同一目录在 1280×720 离屏模式各测 1200 帧。首次运行写入 259 次，最慢帧 1527.01 ms；
第二次运行命中 258 次、未命中 0 次，最慢帧 434.87 ms。两次 ARM 代码缓存状态和机器负载也有差异，
不能把全部变化归因于着色器缓存。首次加载游戏资源仍可能产生长帧。

### 双 JIT 实验（`--dual-jit`）

默认仍是单路。双路仅适用于 `--until-hud` 或不限时窗口，加载和 UI 调用保持串行。HUD 就绪后，为可运行的
客端工作线程创建第二个执行器。[调度器](win64/dynarmic/host/runtime.cpp) 让它与游戏主线程并行执行，
不固定存档里的线程编号。缺少可运行的另一方、需要重新获取锁或正在处理 UI 回调时，按原调度规则运行。

- 两路共用客端地址空间、独占访问监视器和优化后的代码缓存；寄存器、TLS、地址查询缓存和基础层代码缓存分开。
  第二个执行器会增加一份私有代码缓存（上限 192 MiB），没有新增分发 DLL。使用 fastmem 时不支持只写或只执行映射。
- 堆分配索引和调度器各有一把锁。两路重叠时先短暂尝试获取锁，争用持续则阻塞；观察到工作线程完成后，
  前台无需再加锁。两路分别使用自己的客端线程号和地址查询缓存，不在回调里改写调度器的当前线程。
  EGL/GLES 只在前台执行；仅依赖寄存器的深度范围、清屏颜色等 GL 设置可在后台执行器仍忙时继续，
  顶点设置访问分配索引时仍加锁。普通慢调用、映射修改和代码失效等操作等到两路停止后再处理。
  该模式不改变 APK 文件、世界时钟或模拟步长。并发顺序与单路不同，只用于可信 APK 的测试世界。
- `pairs_per_frame` 表示每帧平均配对运行次数，`worker_insns_per_frame` 表示其中第二路的客端指令数。
  `overlap_ms` 是每帧前后台执行区间重叠的时间，含回调、前台连续处理的 GL 设置及等待，不等同于净提速。
  `jit_ms` 按墙钟时间统计，包含配对时等待另一方结束的时间，不将两个线程的时间简单相加。
- `apk_cpu` 覆盖双路独占递增、独立 TLS、并发回调返回与挂起、解除映射后重用及两路代码失效。

配对时两路各有最多 50 万条客端指令的预算。前台先结束时，若另一方仍在运行，便请求它在
下一个安全边界停下。汇合后只清除该次调度请求，保留其他退出原因，后续从保存的 PC 和寄存器继续。
若请求早于实际执行，下一轮保证工作线程有一个不被抢占的短时间片（最多 3.2 万条），其余预算留给后续执行。
双路模式下，独自运行的后台线程每 12 万条指令检查一次调度；通过锁、条件变量或信号量唤醒另一方时，
可以提前交回调度器。启动和单路模式不缩短后台时间片。原生宿主关闭不用的逐导入计数，仍保留总指令数和退出次数。

#### 直接分支合并与 CPU 分组复测（`trace-v6`）

开发版 3.10.100.301421，`win64_test`，单实例、热缓存、双路，`--swap-interval 0 --until-hud --bench-frames 2400`。
真实窗口在 HUD 就绪前放大至 2880×1659，计时期间没有再次调整尺寸。离屏基线是本轮改动前的 `b03eeff`。

| 场景 | 平均 FPS | 后 1200 帧 FPS | P95（ms） | 12.5 ms 内的帧 |
| --- | ---: | ---: | ---: | ---: |
| 基线，1280×720 离屏 | 70.80 | 75.89 | 20.60 | 44.8% |
| 新版，1280×720 离屏 | 82.35 | 79.94 | 17.49 | 67.3% |
| 新版，2880×1659 窗口 | 82.45 | 83.75 | 17.46 | 67.3% |

窗口 P50 11.08 ms，P99 21.93 ms，最慢 306.62 ms，后半程 P95 17.04 ms。
宿主与客端经过时间均为 29108.67 ms。平均超过 80 FPS 不代表每帧都能按时完成。
后台负载和场景细节可能变化，不根据这几次记录推断单项优化的固定加速比。

#### 先前的帧时间与回调争用对照（`b03eeff`）

开发版 3.10.100.301421、1280×720，使用单进程离屏驱动交替测试 4 种锁策略。预热 90 帧后计时
2400 帧，前 600 帧之后分 24 段（每段 75 帧），每种策略合计 450 帧。综合帧率由该策略总帧数除以总耗时计算。
各段负载会波动，这不是跨机器或持续帧率的保证。

| 回调锁策略 | 平均 FPS | 12.5 ms 内的帧 |
| --- | ---: | ---: |
| 原始单锁 | 77.77 | 56.7% |
| 分锁 | 75.46 | 52.2% |
| 短暂尝试再阻塞 | 78.89 | 59.3% |
| 分锁并短暂尝试再阻塞 | 79.52 | 61.3% |

最终构建在 1280×720 真实窗口使用双路、热缓存、`--swap-interval 0` 连测 2400 帧。
**测试期间另有项目和游戏在后台运行**，不与低负载数据直接比较。全程平均 70.00 FPS，后 1200 帧 71.88 FPS；
P50 12.88 ms，P95 20.37 ms，最慢 426.51 ms，44.2% 的帧不超过 12.5 ms。ANGLE 命中 258 次、未命中 0 次。
客端与宿主均经过 34283.89 ms。该轮是常规 HUD 测试，不是稳定 80 FPS 的证明。

#### 先前的按需汇合对照（`f5d3c3b`）

临时驱动在 1280×720 离屏模式计时 2400 帧，前 600 帧后按 `ABCD DCBA CADB` 切换，每段 150 帧，
各策略共 450 帧。同期还有一个真实窗口在运行。分段 P95 的范围不等于合并样本的 P95。

| 策略（第二路每轮最大指令数） | 平均 FPS | 分段 P95（ms） | 12.5 ms 内的帧 |
| --- | ---: | ---: | ---: |
| A：固定 9 万 | 71.19 | 22.00–27.54 | 54.2% |
| B：按需汇合，18 万 | 71.60 | 18.44–23.86 | 43.1% |
| C：按需汇合，32 万 | 76.78 | 16.95–19.88 | 57.1% |
| D：按需汇合，50 万 | 80.36 | 16.67–18.78 | 66.0% |

D 的三段分别为 80.98、76.15、84.37 FPS。正式构建使用 D 的预算，并增加独立调度标志与防饥饿处理；
这组短测不代表正式版长期稳定 80 FPS。

正式构建（同一开发版、1280×720 真实窗口、冷缓存）使用以下命令测 2400 帧；测试时另一个旧版窗口仍在运行：

```powershell
& $exe engine $apk --angle $angle --jit-cache "$work/native-cache" --window --dual-jit --swap-interval 0 --until-hud --bench-frames 2400
```

完整样本 66.90 FPS，P50 13.21 ms，P95 21.15 ms，最长 810.41 ms；39.6% 的帧不超过 12.5 ms。
后 1200 帧 70.31 FPS，P95 20.33 ms，41.0% 的帧不超过 12.5 ms。每帧两路重叠 2.92 ms，
CPU 执行区间累计 14.53 ms，EGL 换帧 0.097 ms。客端时钟和宿主单调钟分别经过 35872.52 ms 和 35872.52 ms。
该测试不代表单实例、最大化窗口或复杂世界的帧率。

#### 先前的固定时间片对照

开启内联独占访问之前的离屏调度对照（开发版 3.10.100.301421，1280×720）：在同一进程内计时 2400 帧，
前 600 帧后按 `ABCD DCBA CADB` 切换，每段 150 帧，每种策略共 450 帧。下面的 P95 是各段范围。

| 第二路预算 | 平均 FPS | 分段 P95（ms） | 60 Hz 达标比例 |
| --- | ---: | ---: | ---: |
| A：18 万 | 59.96 | 20.35–25.49 | 53.3% |
| B：9 万 | 64.26 | 23.30–24.77 | 64.4% |
| C：18 万，每次运行最多 5.5 万 | 58.43 | 20.92–26.55 | 51.8% |
| D：30 万，每次运行最多 5.5 万 | 60.23 | 21.92–24.20 | 55.1% |

B 的吞吐量最高，但长帧并未一致改善。此对照仅用于选择配对预算，不是不同版本的整机加速比。

切换到新版后先用独立进程测试了寄存器 GL 快速路径。1800 帧离屏、热缓存、1280×720，
平均 67.86 FPS，后 900 帧 70.01 FPS，后半程 P95 23.62 ms，50.8% 的后半程帧不超过 12.5 ms。
每帧平均退出 JIT 82 次。该轮同时开着用户窗口；这些数值不是单独运行时的性能保证。
此前测试窗口曾包含最大化、暂停和背包操作，2400 帧平均 51.27 FPS，最慢帧约 2.29 秒。
客端上报两个逻辑核的临时对照没有证明能提高吞吐量，未保留该改动。

### 先前的双路测试（`b66a648`）

开发版 3.10.100.301421 的一次离屏对照：同一进程、同一存档和代码缓存，1280×720，HUD 预热 90 帧后
连续计时 2400 帧。临时测试驱动在前 600 帧后按 `ABC CBA CAB BAC` 切换配对策略，每段 150 帧。
表中 FPS 由每种策略 600 帧的总耗时计算，P95 列为四段各自的 P95 范围，不是合并后的 P95。

| 调度策略 | 平均 FPS | 分段 P95（ms） | 16.67 ms 内的帧 |
| --- | ---: | ---: | ---: |
| A：只运行主执行器 | 66.12 | 22.45–26.47 | 60.0% |
| B：双路，双方各 50 万 | 65.12 | 22.42–26.73 | 65.7% |
| C：双路，第二路 18 万 | 67.33 | 19.43–22.14 | 69.5% |

对照时两路 JIT 始终已创建，A 仅停用配对。结果支持缩短配对时的等待，不证明已稳定 60 FPS。
该版正式构建不自动切换，`--dual-jit` 使用 C，常规启动不创建第二个执行器。

正式双路构建另测真实窗口，1280×720，热缓存，`--window --dual-jit --swap-interval 0 --until-hud --bench-frames 1800`。
全程平均 58.29 FPS，P50 15.68 ms、P95 22.98 ms、最慢 749.90 ms，57.4% 的帧不超过 16.67 ms；
后 900 帧平均 63.64 FPS，P95 21.40 ms。每帧第二路执行约 81 万条客端指令，两个 Run 区间重叠约 1.91 ms。
客端时钟和宿主单调钟均经过 30882.48 ms。这次没有测试最大化、背包和菜单切换。

### 先前的单路实时模式窗口复测（开发版 3.10.100.301421）

`win64_test` 在进入 HUD 前最大化至 2880×1659，`--swap-interval 0 --until-hud --bench-frames 1200 --window`。
这次采样期间每 100 次 Activity 回调记录的界面都是 HUD。整段平均 **55.51 FPS**，P50 16.86 ms，
P95 28.16 ms，最长 710.35 ms，49.4% 的帧在 60 Hz 预算内。最后 600 帧平均 58.25 FPS，
P95 29.18 ms，未达到稳定 60 FPS。客端与宿主均经过 21618.33 ms。CPU 运行函数累计 17.24 ms/帧，
换帧 0.087 ms/帧。此轮为冷缓存，场景及操作不同，不与包含菜单操作的测试直接计算加速比。

另一次将游戏阶段后台时间片缩到 20 万条指令，由于窗口尺寸发生变化且进入了暂停界面，不能归因到
调度改动。没有保留这个实验参数。两组都没有改变世界模拟速率或重复提交上一帧。

### 实时时钟基线（开发版 3.10.100.301421）

第一版实时模式（`4ddea50`）最大化至 2880×1659 的真实窗口，`--swap-interval 0`，1200 帧包含进入设置和返回游戏：
平均 32.93 FPS，P50 23.90 ms，P95 56.22 ms，16.1% 的帧在 60 Hz 预算内，最慢帧 1654.39 ms。
客端与宿主经过时间均为 36440.63 ms；每帧 CPU 运行函数累计 29.24 ms，换帧函数 0.113 ms。
这是混合操作的结果，不能代替纯游戏画面的稳定帧率。离屏 1280×720 的另一次 600 帧测试为 36.69 FPS，
P95 34.70 ms，包含首次加载长帧。两次场景、分辨率与缓存状态不同，不作为窗口和离屏的性能对照。

### 背包和聊天回归（开发版 3.10.100.301421）

临时原生输入测试使用本地游戏包：进入 `win64_test`，打开 `inventory_screen_pocket`，
点击搜索栏输入“石头”、退格至“石”，检查结果列表变化；返回 HUD，打开 `netease_chat_screen`，
点击输入框输入中英文、退格、退出，再次进入背包。测试投递的是已提交的文本事件，不自动操作系统输入法或发消息。
缺失方法的处理限于已知签名；不统一伪造 JNI 成功。

同机 1280×720、热缓存离屏测 600 帧，平均 40.06 FPS，中位数 20.87 ms，P95 34.04 ms，
最慢 714.93 ms。另一个临时对照版在同进程中按快 / 慢 / 慢 / 快每段 30 帧交替运行 10 轮，
只改变绘制调用是否退出 JIT，缓冲复用相同。每帧退出 CPU 次数从 1,312 降至 792，
每轮配对平均帧时间差的中位数约 0.44 ms。快速组碰到一次重负载区段，总体平均为 44.53 FPS，
对照组为 47.47 FPS；不能据此声称整体帧率提升或已稳定 60 FPS。

### 窗口与离屏对照（开发版 3.10.100.301421，1280×720）

同一版宿主、同一 APK 和世界，分别用相同起始缓存副本请求换帧间隔 0。两次独立运行都没有恢复缓存块。
HUD 后预热 90 帧，各测 600 帧，窗口 15.37 FPS、pbuffer 30.72 FPS。但 CPU 运行函数也从
55.99 ms/帧变到 28.94 ms/帧，单靠这两个数字不能判定差异来自呈现方式。

为控制负载差异，另用临时诊断版，在同一进程、同一个 EGL 上下文按“窗口 / 离屏 / 离屏 / 窗口”
轮换。每段 30 帧，段末等待 GPU，切换本身不计时。完成 7 轮、每种 420 帧，未剔除卡顿：

| 表面 | 平均 FPS | CPU 运行函数 ms/帧 | eglSwapBuffers ms/帧 |
| --- | ---: | ---: | ---: |
| 窗口 | 15.35 | 54.52 | 0.216 |
| pbuffer | 17.29 | 51.29 | 0.015 |

逐轮配对的帧时间差中位数为窗口多 1.94 ms。两种模式都在真实绘制，不是同一帧的重复回放。
数据不支持“改为窗口能大幅提速”；CPU 运行时间已经超过 60 FPS 的整帧预算。
当时延长交替测试时在第 1,893 tick 遇到缺少的客端 `dl_iterate_phdr`。后续增加了客端 ELF 枚举和
仅限虚拟进程自身的栈读取适配，不枚举 Windows 模块或访问外部进程。这次没有完成每种 600 帧的交替测试，
也不能保证持续运行稳定。交替逻辑不属于分发版，正常的窗口模式始终呈现到 HWND。

### 先前的离屏 600 帧实测（开发版 3.10.100.301421，1280×720）

启用计数分支合并和 NDK 短调用后，单实例热缓存运行 `win64_test` 静止视角（预热 90 帧后
连续测 600 帧）为 **20.17 FPS**。帧间隔中位数 42.92 ms，P95 69.26 ms，P99 88.21 ms，
最慢 1,826.58 ms。共 63,080 次绘制，每帧平均退出 CPU 1,430 次，CPU 运行函数占 42.45 ms。
该次进程共恢复 144,261 个优化块，计时区间仍新编译了 10,679 个块。尚未证明最长卡顿由哪一项引起。
同一分辨率和测量方式并不保证场景与机器负载完全一致，不应将单次差值当成稳定加速比。

上一版（`60a2722`）本机 `win64_test` 静止视角，单实例热缓存测得 17.56 FPS，帧间隔中位数 49.37 ms、
P95 82.20 ms、P99 109.39 ms，最长 1,929.23 ms。计时区间有 59,146 次绘制、14,520 个新编译块；
每帧平均执行约 502 万条客端指令，退出 CPU 2,026 次，CPU 运行函数合计 48.62 ms/帧。
仍未达到 60 FPS（整帧预算 16.67 ms）。另两次 600 帧测得 14.77 和 19.17 FPS，其启动期或
测量期有并行实验，不能用来单独归因缓存收益。旧版短测覆盖的场景不同，不能直接比较提升幅度。

### 旧 C++ 基线（开发版 3.10.100.301421）

32 tick 时 17 次换帧、152 次绘制，1280×720 RGB 像素哈希与对照版一致。带缓存的长测中，
第 599 tick 收到就绪事件，661 收到 RPC 回调，909 确认关卡，987 确认 `win64_test` 的
`hud_screen`，1077 结束。最后一帧可见草地、天空和控件。全程约 145 秒，包括启动和加载。
从 HUD 回调到结束的 90 次换帧约 4.56 秒（按日志时间估算），包含地形加载，期间还有另一实例在启动。

另外用临时 C++ 计时版在 HUD 后先等待 90 次换帧，再按“读回 / 不读回 / 不读回 / 读回”
各测 30 帧。静止视角、离屏、单次短测：正常全帧读回合计约 24.4 FPS，禁用宿主额外读回约
26.5 FPS。读回约 3.5–3.6 ms/帧；包含寄存器交接的 Dynarmic 运行调用合计约 28–35 ms/帧。
当时的版本仍每帧读回。这不是窗口呈现、移动或联机帧率，也不能据此声称稳定 30 FPS。

## 旧版对照实验（以下命令不属于 C++ 运行时）

Windows x64，实测 Python 3.13 x64。依赖版本见 requirements.txt；使用下面的隔离目录，不写全局 Python 环境。

```powershell
$work = New-Item -ItemType Directory -Force .tmp/apk-host
$env:TEMP = $env:TMP = $work.FullName
$env:PYTHONPATH = Join-Path $work.FullName 'deps'
$env:PYTHONDONTWRITEBYTECODE = '1'
$src = 'tools/spike/apk_host'
python -m pip install --disable-pip-version-check --no-cache-dir --target $env:PYTHONPATH -r "$src/requirements.txt"
```

### 可选：复用 Win64 x64 的 Dynarmic 后端

在仓库根目录的 **x64 Native Tools** 环境中运行（MSVC、CMake 3.24+、Ninja、Git、curl 和 tar）。
首次构建脚本下载固定的 [Dynarmic 版本](https://github.com/h-sumiya/dynarmic/tree/91b91175be4ea35733da9e40329fad3adef7dfcc)、
该版本的 x64 依赖及 Boost 头文件到 `.tmp/apk-host/dyn-check`，不修改全局依赖或加入主产品构建。
如果只需要 Dynarmic，可在上述 pip 命令中改用 `requirements-base.txt`，不安装 Unicorn。
执行完整双后端对照测试仍需 `requirements.txt`。

```powershell
$env:NL_DYNARMIC = .\tools\spike\apk_host\win64\dynarmic\build.ps1
$env:NL_ENGINE_APK = 'local/apk/dev_launcher_3.10.100.301421.apk'
$env:NL_ANGLE = Join-Path $env:ANDROID_HOME 'emulator/lib64/gles_angle'
$cache = Join-Path $work 'dynarmic-code'
$frame = Join-Path $work "dyn-$(Get-Date -Format yyyyMMdd-HHmmss).png"
python -B "$src/run.py" engine $env:NL_ENGINE_APK --dynarmic $env:NL_DYNARMIC --jit-cache $cache --angle $env:NL_ANGLE --ticks 160 --frame $frame --progress > "$work/dyn.json"
Get-Content -Raw "$work/dyn.json" | ConvertFrom-Json | Format-List cpu_backend,paused,blocked,jit,graphics
python -B -m unittest tools.spike.apk_host.test_dynarmic -v
.\tools\spike\apk_host\warm.ps1 --at 25 --steps 7 --repeat 2 --jit-cache $cache
```

- `run.py`、`native.py`、`warm.py` 通过 `--dynarmic DLL路径` 选择新后端；`warm.ps1` 还识别
  `NL_DYNARMIC`，不设置它时沿用 Unicorn。Dynarmic 自带原生短调用和时间片，不与
  `--native-libc` 或 `--fast` 混用。没有静默切换到 Unicorn 的回退路径。
- [CMake](win64/dynarmic/CMakeLists.txt) 只接受 Windows x64 输出，只开启 A64 客端前端；
  不编译 A32 指令翻译器、其他宿主代码生成器、LLVM、Zydis 编码器或上游测试。
  唯一仍需要的 A32 源文件是公共 IR 打印器引用的寄存器名称表 `a32_types.cpp`。
  本机 Release DLL 为 5,306,368 字节（5.06 MiB），PE 导入表只有 KERNEL32.dll。
  这是替代 Unicorn 和短调用 DLL 的组件，不含 ANGLE、Python 或游戏。分发还需随附上游和依赖的许可说明。
- [C++ 核心](win64/dynarmic/cpu.cpp) 只用一个 JIT，客端线程使用独立的 ARM64 上下文和 TLS。
  低 35 位地址范围内的普通读写页可走直接页表，其他地址、权限检查和跨页访问走受检回调。
  只使用本地可信样本；不支持动态自修改代码、任意系统调用或未实现指令的解释器回退。
- `--jit-cache` 可选，只使用自己控制的私有目录，**缓存含可执行机器码**，不要指向下载目录、共享目录、
  APK 或业务卷。只注册重定位后只读可执行的 ELF 段，以段内容、基址和库名作标识。
  优化代码能跨进程恢复，普通编译块、客端堆和 GPU 状态不能；不要把缓存当成快照。
  更换 DLL、CPU 或编译配置后使用新的缓存目录。
- 同机 3.10.100.301421 实测：两后端到 32 和 160 tick 的 PNG 哈希分别一致。
  160 tick（145 次换帧、2,584 次绘制）Unicorn 快速模式约 54.4 秒，Dynarmic 两次约 35.4 / 35.1 秒。
  第二次恢复 16,225 个优化块，但仍编译约 53 万个基础块，缓存本身的收益有限。
  进程内 25 → 32 tick 恢复加重测约 2.1 秒。数据来自单机短窗口，不外推完整启动或游戏帧率。
  Dynarmic 的长测结果与限制见下文，和较早的 Unicorn 记录分开。

### 从零构建一个无 DEX 的 APK，验证 ARM64 软件绘制

仅构建样本时需要 `ANDROID_NDK_HOME`（实测 r27）和 `ANDROID_HOME`（平台 35、Build Tools 35.0.1）。
`fixture/build.ps1` 用 NDK Clang 和 aapt2 生成未签名的测试 APK，供本工具读取，不需要安装。

```powershell
pwsh -NoProfile -File "$src/fixture/build.ps1"
$env:NL_SMOKE_APK = "$work/fixture/smoke.apk"
python "$src/native.py" $env:NL_SMOKE_APK "$work/frame-$(Get-Date -Format yyyyMMdd-HHmmss).png"
```

[smoke.c](fixture/smoke.c) 由 ARM64 客端逐像素绘制测试图。宿主调用
`ANativeActivity_onCreate`，派发 start、resume、窗口和退出回调，接收
`ANativeWindow_unlockAndPost` 提交的 RGBA8888 像素并写 PNG（不覆盖已有文件）。
可用 `--lib libfoo.so` 指定另一个有同类入口的库。只支持同步的软件绘制，不解析 Manifest 选择入口，
没有输入队列、通用 Looper 或 EGL。这里的 320×180 测试图**不是**游戏画面。

### 已有的两个 APK

```powershell
$env:NL_AGENT_APK = 'android/app/build/outputs/apk/release/app-release.apk'
$env:NL_ENGINE_APK = 'local/apk/dev_launcher_3.10.100.301421.apk'
python "$src/run.py" agent $env:NL_AGENT_APK
python "$src/run.py" engine $env:NL_ENGINE_APK --activity
python "$src/run.py" engine $env:NL_ENGINE_APK --probe > "$work/report.json"
$LASTEXITCODE   # 当前样本预期为 2：工作线程遇到尚未实现的调用
Get-Content -Raw "$work/report.json" | ConvertFrom-Json | Format-List blocked,lr,lifecycle,asset_opens,distinct_calls
python -m unittest tools.spike.apk_host.test_host tools.spike.apk_host.test_vfs -v
```

不带选项的 `engine` 只运行构造、主库 `JNI_OnLoad` 和版本查询；`--activity` 还会等到
GameActivity 工作线程就绪后返回。`--probe` 运行引擎工作线程、事件循环与启动回调。不指定
图形后端时，当前开发版在首次调用 `eglGetDisplay` 时停下，不会用假句柄继续跑。

### 启用真实的 EGL / GLES 离屏渲染

`--angle` 隐含 `--probe`，参数是**可信的 x64 ANGLE DLL 目录**。这里复用 SDK 中现有的
`libEGL.dll`、`libGLESv2.dll` 及其依赖，不启动 emulator，不加载系统镜像，也不分发 DLL。
Windows 动态库在宿主进程中运行，不要将参数指向 APK 解包目录。

```powershell
$env:NL_ANGLE = Join-Path $env:ANDROID_HOME 'emulator/lib64/gles_angle'
$frame = Join-Path $work "engine-$(Get-Date -Format yyyyMMdd-HHmmss).png"
# 有界冒烟：到达 32 次客端 MainActivity.tick 后退出，成功返回 0。
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --ticks 32 --frame $frame > "$work/smoke.json"
$LASTEXITCODE
# 继续到第一个未支持的接口（退出码 2）或 40 次外层空轮询。
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE > "$work/engine.json"
$r = Get-Content -Raw "$work/engine.json" | ConvertFrom-Json
$r | Format-List blocked,paused,ticks,asset_opens,lifecycle
$r.graphics
$r.filesystem
python -m unittest tools.spike.apk_host.test_host tools.spike.apk_host.test_vfs -v
```

`--ticks` 取 1–1200，计数的是收到的 Java 回调，不是世界 tick、FPS 或换帧数。
`--frame` 在有成功的交换时将最后一次交换前读回的 RGBA 缓冲写为 PNG，不覆盖已有文件。
`graphics.uniform` 为真表示所有像素都一样。`blocked` 记录未支持的接口或执行错误，
`paused` 表示正常停在探测预算或指定 tick 目标。`logs` 中部分日志保留原始格式串。
测试中的 APK 和 ANGLE 用例只在显式设置对应环境变量后运行。

### 复现更深的资源加载

没有指定停止条件时默认只做 40 轮探测。33% 是这一预算下的画面，不是固定的启动故障。
继续用上面的 PowerShell 环境运行：

```powershell
$frame = Join-Path $work "deep-$(Get-Date -Format yyyyMMdd-HHmmss).png"
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --ticks 180 --frame $frame > "$work/deep.json"
$r = Get-Content -Raw "$work/deep.json" | ConvertFrom-Json
$r | Format-List paused,blocked,ticks,guest_ms,heap,graphics
```

在 3.10.100.301421 上，冷启动到第 162 次回调时画面为 61%，第 180 次为 70%（165 次交换、
2,964 次绘制）。中间的 UI 解析很慢，单次回调可能耗时数分钟。调度器在有资源请求或堆状态改变时
延长单轮预算，最多 8,192 个时间片。离屏换帧按 60 Hz 补足虚拟时钟，不重复计入已执行的时间片。
`guest_ms` 是客端时间，不代表实际用时。

[GuestHeap](heap.py) 对可释放的 C 分配按 16 字节对齐尺寸复用，JNI 句柄另按会话生命周期分配。
初始映射 128 MiB，按需扩展，地址空间上限 2,560 MiB。堆位于线程栈与共享库之间，不预先提交全部页。本次 180 tick 复用 4,597,737 次，映射 240 MiB，
存活的 malloc 请求约 124 MiB。这不含引擎 ELF、GPU、Python 元数据等，不是整个进程的工作集。

### 可选 Win64 原生短调用模块

Windows x64 + MSVC，使用已安装的 Unicorn 2.1.4 wheel 的头文件及同一份 DLL。
模块处理短 memcpy/memmove、memset、memcmp、memchr、strlen、strcmp、strncmp，
并为 malloc/free、互斥锁加锁解锁直接转发参数，复用宿主的分配器和调度器。
新 DLL 在满足目标缓冲区长度约束时还处理部分 `__*_chk` 接口，以及 `ldexpf`；旧版 v1 自动回退。
一次本地进世界调试中，`ldexpf` 经 Python 调用了 6,291,456 次。用同一段 AArch64 循环测试 10 万次
`ldexpf(1.5f, 0)`，旧 DLL 回退耗时 3.44 秒，新 DLL 原生路径耗时 0.014 秒。
这只是单项吞吐，不是完整启动加速比。
超出范围和其他接口仍由 Python 处理。只传入自己构建的可信 DLL。

```powershell
$uc = python -c "from pathlib import Path; import unicorn; print(Path(unicorn.__file__).parent)"
cmake -S "$src/win64" -B "$work/win64" -A x64 "-DUNICORN_DIR=$uc"
cmake --build "$work/win64" --config Release
$env:NL_NATIVE_LIBC = Join-Path $work 'win64/Release/nl_guest_libc.dll'
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --ticks 32 --native-libc $env:NL_NATIVE_LIBC > "$work/native.json"
python -m unittest tools.spike.apk_host.test_host tools.spike.apk_host.test_vfs -v
```

`native_calls` 是 Win64 处理的次数，已包含在 `calls` 总数里。本机启用后，174 tick 时仍为 70%，约 1,444 万次内存和字符串调用在 C++ 完成。
另有 `heap_fast_dispatch` 统计的是单独走原生参数转发的堆操作，不是原生分配器调用。可选桥使用固定版本绑定的
`_uch` 取得同一引擎实例；升级 Unicorn 要重新验证 ABI。没有 DLL 时不传此选项。

### 日常调试：一次启动，重复测试一小段

在仓库根目录，完成上面的 Python 依赖和 SDK 环境设置后，使用 [warm.ps1](warm.ps1)。
默认使用本地 3.10.100.301421 APK 和 SDK ANGLE，可设 `NL_ENGINE_APK`、`NL_ANGLE` 覆盖。
未指定 Dynarmic 时脚本用 MSVC x64 构建或复用 `.tmp/apk-host/rapid` 的加速 DLL，不改变发布包。

```powershell
# 等到 checkpoint_s 出现。回车：从检查点重跑；r 回车：重载适配层然后跑；q 回车：结束。
.\tools\spike\apk_host\warm.ps1 --at 25 --steps 7
# 自动跑两次，输出 JSON Lines，可比较 frame_sha256、draws、assets。
.\tools\spike\apk_host\warm.ps1 --at 150 --steps 10 --repeat 2
# 排查 Python 初始化，可选用更晚的检查点；首次仍要等到该 tick。
.\tools\spike\apk_host\warm.ps1 --at 655 --steps 20 --probe
# 从独立的内存卷尝试离线进入测试世界，不读写真实存档。
.\tools\spike\apk_host\warm.ps1 --at 655 --steps 500 --world
```

`--at` 是检查点的 tick 数，`--steps` 是每轮从该点继续执行的 tick 数。此处 `--probe` 在
**恢复后**启用只读 Python RPC，不会提交启动世界的请求。互斥选项 `--world` 经过同一探测后，
每轮只在隔离卷中提交一次启动请求。方法调用失败或未在窗口内取得目标结果时，
批量探测返回非零。交互模式可修正后再试。`r` 适用于 runtime、jni、file_api、scheduler、
angle、offline 的方法修改。改初始化、数据布局、加载器、DLL 或检查点之前的行为需重启。

| 同机实测窗口 | 首次建立检查点 | 每次恢复（已计入重测） | 每轮重测总耗时 |
|---|---:|---:|---:|
| 25 → 32 | 约 14 秒起 | 约 1.6–1.8 秒 | 约 2.0–2.3 秒 |
| 150 → 160 | 42.7 秒 | 2.0–2.1 秒 | 10.1–10.8 秒 |

第二组窗口内仍有 1,302 次资源请求，两轮均为 145 次换帧、2,584 次绘制，帧哈希一致。
同机独立冷启动至 32 tick，普通调度约 18 秒，启用 `--fast` 约 15 秒；均非完整进游戏耗时。
`run.py` 也可单独传 `--fast --native-libc ...`。它用原生基本块计数代替逐条指令计数，
时间片可能跨出一个基本块，线程交错可能不同。复核时序问题时去掉 `--fast`，或直接调用
`python "$src/warm.py" $env:NL_ENGINE_APK --angle $env:NL_ANGLE --native-libc $env:NL_NATIVE_LIBC`。

[checkpoint.py](checkpoint.py) 只在同一进程、同一 APK 内使用，保留一份可写客端内存、
线程上下文、堆、JNI、内存卷和文件描述符。每轮重建 ANGLE 上下文，回放记录的 GL 输入并核对
返回值及客端写入，不复用原生句柄。图形记录限 50 万次调用和 512 MiB 字节载荷。
检查点会增加内存占用；退出即丢弃，不写磁盘，不支持外部业务卷或跨进程恢复。
真实回归测试可设 `$env:NL_WARM_PROBE='1'`，运行
`python -m unittest tools.spike.apk_host.test_checkpoint -v`，比较不中断运行和恢复后连续两轮的输出。

### 缺少接口时，就地重试

长时间调试可给 `run.py` 或 `warm.ps1` 追加 `--retry-imports`。缺少 libc、JNI 或 GLES 适配时，
运行暂停，stderr 打印线程、tick 和缺少的接口。修改适配方法后输入 `r`，重载并在同一 guest 调用处重试；
`q` 或输入结束则按原来的失败路径返回。不需要重新走 ARM64 启动或重放已接受的进世界脚本。
只处理显式标记为 `MissingAdapter` 的未处理调用，不捕获内存错误、RPC 失败或其他异常。
这是交互调试模式，CI 不要加。改 ABI、初始化、存储布局仍需重启。

### 等引擎回调，而不是猜进度

```powershell
$frame = Join-Path $work "ready-$(Get-Date -Format yyyyMMdd-HHmmss).png"
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --native-libc $env:NL_NATIVE_LIBC --until-ready --progress --frame $frame > "$work/ready.json"
$r = Get-Content -Raw "$work/ready.json" | ConvertFrom-Json
$r | Format-List engine_ready,ready_at_tick,top_screen,paused,blocked,heap
```

停止条件 `--ticks`、`--until-ready`、`--until-interpreter`、`--until-python`、`--until-world`、`--until-hud`、`--until-pause` 互斥。`--until-*` 在第 180 次 tick 后给资源线程更长的 CPU 时间片，
最多轮询 4,096 次。只在收到 `MainActivity.setRuntimeMsg` 的 JSON 字段
`native_call_rn == "event:engineIsReady()"` 时置 `engine_ready`。这是 Android 版
[OfflineLauncher](../../../android/app/src/main/java/dev/netherlink/game/OfflineLauncher.java)
开始尝试 Python 桥的时机，并不表示 Python 桥、登录或存档已就绪。
`ready_at_tick` 记录当时已完成的 tick 数，`top_screen` 只保留最近一次界面名，不输出其他业务消息。
`--progress` 向 stderr 输出时间、回调和资源请求计数等，业务阶段变化时立即报告，不必等下一次定时输出；
stdout 仍是最终 JSON。ANGLE 也可能向 stderr 写入编译器警告。

本机一次完整冷启动（启用 Win64 模块）：`paused="engine ready"`、`engine_ready=true`、
`ready_at_tick=599`，585 次换帧、10,944 次绘制、20 个客端线程。最后一帧为 **72%**；
进度条不是协议状态。客端时间 12.569 秒，实际约 8 分钟。工作集超过 2 GiB，
此前探测到该事件时客端堆映射已达 400 MiB；切换到更大的地址空间是为了给后续初始化留余量。

### 区分解释器启动、业务桥可用和进入世界

| 停止条件 | 需要的证据 |
| --- | --- |
| `--until-ready` | 收到引擎就绪事件 |
| `--until-interpreter` | 从客端的 `sys.modules` 确认游戏模块 `clientlevel` 已加载，不发送 RPC |
| `--until-python` | 游戏自己算出 6 × 7，通过 `nativeJsCall` 回传答案和解释器版本 |
| `--until-world` | 上述 RPC 验证通过，启动脚本返回成功且 `clientlevel` 确认存在有效关卡 |
| `--until-hud` | 仍在关卡中，游戏报告玩法界面，随后出现有绘制调用的非纯色新帧 |
| `--until-pause` | 在 HUD 之后向客端发送 Esc，确认进入 `pause_screen` 且画面改变 |

```powershell
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --native-libc $env:NL_NATIVE_LIBC --until-interpreter --progress > "$work/interpreter.json"
(Get-Content -Raw "$work/interpreter.json" | ConvertFrom-Json).interpreter
```

[interpreter.py](interpreter.py) 限于样本使用的 64 位 CPython 2.7 release ABI。只在客端堆范围内
只读检查字典结构和 `sys.modules['sys']` 的对象身份，不执行客端脚本、不读取 Windows 进程地址。
报告只包含平台、版本和少数已知模块名；布局不匹配时不猜测结果。它不是业务调用接口。

启动时通过 `nativeCopyInnerAsset` 让引擎选择资源，按需把 APK 内的 `vanilla.mcp` 等文件挂进
虚拟目录，供 `fopen` 使用。内部数据根、应用文件目录和旧外部存储不能混为同一个路径。
例如把旧目录错误指向应用外部目录，会导致引擎停在存档迁移对话框。

```powershell
# 已设置 NL_ENGINE_APK、NL_ANGLE 和 NL_NATIVE_LIBC。只使用本地、可信的开发版 APK。
python "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --native-libc $env:NL_NATIVE_LIBC --fast --until-python --progress > "$work/python.json"
$r = Get-Content -Raw "$work/python.json" | ConvertFrom-Json
$r | Format-List paused,blocked,ticks,engine_ready,top_screen
$r.offline | ConvertTo-Json -Depth 5
```

[offline.py](offline.py) 在收到就绪事件后的 `MainActivity.tick()` 内，沿 ARM64 客端原调用栈转入
`nativeJsCall`。不在宿主调用 Python eval，不需要安装或转译 NetherLink APK。
`--until-python` 必须收到匹配的 `Callback.Result`、成功码和正确的计算结果及解释器版本，
单独收到 `engineIsReady`、回调被拒绝或看到加载动画都不算成功。
每次只有一个请求在途，迟到或不匹配的结果不会被下一条请求消费。

实验选项 `--until-world` 先做相同探测，再用仓库现有的
[nl_start_world.py](../../../android/app/src/main/resources/netherlink/nl_start_world.py)
尝试启动 `win64_test`。该选项依赖源码树中的脚本；默认卷只在当前进程内有效。
若传入业务自定义的持久卷，脚本会使用其中的同名测试世界，请使用独立的测试卷。
只读探测在收到 `Reject(-1)` 后可重试，确认关卡时也会重试尚未就绪的结果；启动脚本至多提交一次。
只有 `offline.in_world=true` 才表示收到了进世界的确认。

要等到玩法画面，使用更严格的目标（热测对应 `--hud`，不与 `--world` 同用）：

```powershell
$frame = Join-Path $work "hud-$(Get-Date -Format yyyyMMdd-HHmmss).png"
python -B "$src/run.py" engine $env:NL_ENGINE_APK --angle $env:NL_ANGLE --dynarmic $env:NL_DYNARMIC --jit-cache $cache --until-hud --settle-frames 120 --progress --frame $frame > "$work/hud.json"
$r = Get-Content -Raw "$work/hud.json" | ConvertFrom-Json
$r | Format-List paused,blocked,ticks,top_screen
$r.offline.hud
```

`--until-hud` 只在关卡 ID 有效后，按 Android 运行时的规则隐藏已知的 `launcher_scene`，
再用客端 `GetTopUI()` 确认 `hud_screen` 或 `in_game_play_screen`。不会把超时当作成功。
`offline.hud` 记录关卡 ID、界面名、启动器处理结果和后续帧号；
`paused="hud ready"` 用于定位可见画面，不证明键鼠输入或帧率达标。
需长测时可设 `$env:NL_HUD_PROBE='1'` 再运行 `python -m unittest tools.spike.apk_host.test_offline.OfflineTests.test_real_hud`。

**Dynarmic 长测（3.10.100.301421，1280×720，ANGLE D3D11）**：一次调试会话中，
第 661 tick 收到 Python 回调，662 启动存档，909 确认关卡。第 979 tick 的回调给出
`["win64_test", "hud_screen"]`，第 965 次换帧满足 HUD 条件。最初只看到灰色背景和控件，
继续约 64 帧后可见草方块和天空。`--settle-frames N` 额外等待真实换帧，报告 `settle.frames/seconds/fps`，
只适用于 `--until-hud` 和 `--until-pause`，不以等待本身判定地形正确。

将上面命令中的 `--until-hud` 换成 `--until-pause`（换一个未使用的 PNG 路径）可测输入：
通过 GameActivity 注册的 `onKeyDownNative` / `onKeyUpNative` 发送 Esc，不接管 Windows 键盘或光标。
`keyboard.down/up` 是两个调用的返回值；验收还要求客端报告暂停界面，等待淡入并比较图像。
实测首次按键后出现暂停菜单，第二次回到 HUD，随后连续 60 次换帧耗时 15.66 秒（约 3.83 FPS）。
没有完整键鼠支持。本轮调试中使用过接口热重载和调度续跑，不是最终代码的一次无人值守冷启动。

**已知问题**：更晚再次尝试打开暂停菜单时，关卡仍有效，但客端进入 C++ 异常终止流程，
报告 `std::bad_function_call`。不能据此断言按键是根因。异常诊断只枚举客端 ELF，
不访问其他进程。未验证长时间稳定性或存档重启后的持久性。

**Unicorn 实测：Python RPC 已通过。** 3.10.100.301421 + Win64 加速 DLL + `--fast`，一次独立冷启动
耗时 381 秒（同时有其他测试）。第 599 tick 收到引擎事件，第 600、604 tick 收到 `Reject(-1)`，
第 661 tick 收到成功码 0 和 `{"ret":[42,"2.7.13"]}`，`paused="python ready"`，`import_errors={}`。
第 655 tick 的调试快照恢复实测约 3–8 秒，不含之后的 Python 初始化时间。

之前的 `singletonMgr` 和 `webview` 实际已经在执行。二者都在间接导入 `random` 时失败：
客端可以打开 `/dev/urandom`，但 `fstat` 对其返回 EBADF。现在每次打开分配独立的虚拟描述符，
`stat` 和 `fstat` 报告一致的设备信息，随机字节仍由 `os.urandom` 提供。无需替换游戏模块。
解压后的 `vanilla.mcp` 只在首次读取时缓存并按卷写时复制，避免大量反向 seek 反复解压。

**离线存档**：脚本的 `execfile` 已返回 `{"ret":null}`；客端在
`/sdcard/files/minecraftWorlds/win64_test/` 生成 `level.dat` 与 `db/CURRENT`。
`offline.save_files` 只记录文件的逻辑字节数，不能替代 `in_world`。默认不写入 Windows 存档目录。

Unicorn 历史调试记录：从第 655 tick 恢复的旧会话在第 694 tick 出现原生内存访问错误。
不经过快照的会话已到 `world_loading_progress_screen - local_world_load`，客端记录了
`Player connected: NetherLink`。另一次冷启动中，第 908 tick 耗尽了原来的 1,536 MiB 客端堆。
扩容并续跑后，记录到 67,355 次资源请求、893 次换帧；此时 `uc_emu_start` 返回 Windows
原生写访问错误。未确认根因；非快照模式也可能发生。未收到有效关卡确认，尚不能据此判断可玩。

该会话停止时，堆映射约 1,872 MiB，存活 malloc 请求约 871 MiB；差额还包含宿主句柄、
对齐填充和等待复用的块。现在大于 4 KiB 的分配每翻倍分成 16 个大小档，允许相近大小的纹理缓冲复用，
客端可访问的逻辑长度仍按请求记录。扩容和分档不代表转译器访问错误已解决。
复测这段应给足 tick 预算，例如 `warm.ps1 --at 655 --steps 500 --hud --retry-imports`。

```powershell
python -m unittest tools.spike.apk_host.test_offline -v
# RPC 冷启动验收测试（需上面的环境变量，耗时较长）：
$env:NL_PYTHON_PROBE = '1'
python -m unittest tools.spike.apk_host.test_offline.OfflineTests.test_real_guest -v
```

### Windows 运行时体积与分层

本机按文件字节数测算，单位 MiB，不含游戏 APK、解压缓存、调试符号、工作台 UI 和系统库：

| 项目 | 大小 | 口径 |
| --- | ---: | --- |
| Unicorn DLL | 9.15 | wheel 中的多架构版本 |
| ANGLE EGL + GLESv2 | 12.36 | 本机 D3D11 路线，使用 Windows 自带的 D3D 编译器 |
| 可选 Win64 短调用模块 | 0.11 | MSVC Release |
| 便携 Python 实验目录 | 50.35 | 已包含上述三项和 Python、扩展、标准库；ZIP 约 19.37 |
| 原生 agent_core 链接小样 | 约 1.1 | 单独实测，不是完整宿主，不能直接当作最终增量 |

便携实验用本机 CPython 3.13 x64 的解释器、按导入依赖筛选的模块和私有 DLL，
已跑通 32 tick 游戏探测。该样本 EXE 和 DLL 共 33.59 MiB，加上 .pyd 为 45.57 MiB。
这不是发布包；单独复制 EXE 和 DLL 会漏掉 .pyd 和 Python 模块。
PyInstaller 直接生成的目录约 53.66 MiB，但本机调用 Unicorn 时异常退出，未采用。

`engine` 模式只读游戏 APK。`agent` 只是独立的兼容测试，不是 Windows 运行游戏的依赖。
建议 Windows 直接链接 [NetherLink::agent_core](../../../src/agent/core/CMakeLists.txt)，复用会话、
存储、RPC 和 RuntimeHub；Android 生命周期、离线启动和客端回调仍需适配。静态 .lib 不随成品分发。
保留当前转译和图形后端时，原生运行时可先按 **25–35 MiB** 预算，另带 d3dcompiler_47.dll
约加 4.69 MiB。该范围为设计估算，未构建出全 C++ 宿主。

本机另用 MSVC x64 Release 小程序静态链接上述业务模块，不加载 Android agent，
在临时目录里调用了 `world.configure` 和 `world.list`，验证配置可写回、可枚举。
列表中的 `configured=true` 不等于 `created=true`。实际接入建议让 Windows 原生进程负责控制面，
单独的转译进程负责游戏。关键约束是 [StoreOptions](../../../src/agent/core/include/netherlink/agent/mod_store.hpp)
的 `filesDir/worldRoots` 使用真实文件系统路径；必须与游戏客端挂载共享同一份内容。
当前默认的进程内内存卷并不提供这种跨进程共享。

### Windows 原生存档配置 → 客端文件系统

[world_store.cpp](win64/world_store.cpp) 直接静态链接 `NetherLink::agent_core`。
这个独立的 Win64 测试工具只开放 `world.create`、`world.configure`、`world.list`，
不启动网络服务。MSVC Release 实测约 0.71 MiB，不是完整的游戏运行时。

```powershell
cmake -S . -B "$work/store" -A x64 -DNETHERLINK_BUILD_SPIKES=ON
cmake --build "$work/store" --target nl_spike_world_store --config Release
$env:NL_WORLD_STORE = Join-Path $work 'store/tools/spike/Release/nl_spike_world_store.exe'
python -m unittest tools.spike.apk_host.test_offline.OfflineTests.test_native_agent_to_guest_world_request -v
$files = Join-Path $work 'sample-files'
'{"id":"win64_test","seed":"4389","difficulty":"hard"}' | & $env:NL_WORLD_STORE $files world.create
& $env:NL_WORLD_STORE $files world.list
```

给 `--until-world`、`--until-hud` 或 `--until-pause` 追加 `--world-config "$files/nl/worlds/win64_test.json"`，将单份配置快照
只读挂到 `/data/files/nl/worlds`，世界 ID 取自配置。不会把 Windows 目录暴露给 APK。
测试验证了 C++ 创建、更新、枚举、客端读取和启动请求参数；没有验证游戏已消费配置。
这不是双向同步，世界数据和资源包仍需单独挂载。

## 实测与结论

- NetherLink 0.1.2：26 个构造函数、JNI 1.6，原生返回版本、`arm64-v8a` 和未启动的 agent 状态。没有启动联网服务。
- 开发版 3.10.100.301421：APK 内只有 ARM64 库。递归装入主库和 8 个包内依赖，执行
  1,002,794 条重定位和 1,519 个构造函数。主库 JNI 1.4，两个版本方法返回
  `1.21.130` / `3.10.100.301421`。GameActivity 动态注册 24 个方法，创建工作线程并完成就绪握手。
- 无图形后端也能从 APK 读取 `assets/assets/bootstrap.json` 并进入 `android_main`。
  实际调用动态注册的 start、resume、surface created/changed、focus 五个方法。
  通过客端管道收到了 `0b 0c 01 03 07`，不是仅在宿主记录五次调用。
- 本机 Intel Arc B390 + ANGLE D3D11：EGL 1.5、OpenGL ES 3.0、1280×720 pbuffer。
  早期交换是纯色清屏。当前样本加载了字体、纹理和着色器，经过真实的 GL 绘制出现标题与进度条。
  本机冷启动到 25 次 tick 时，已提交 10 帧、发出 19 次绘制调用。可用
  `graphics.uniform`、`graphics.draws` 和 PNG 一起核对。ANGLE 编译 HLSL 时可能在 stderr 输出警告。
- 不指定 tick 目标的探测按轮询预算暂停。本次收到 39 次 tick，24 次换帧，285 次绘制。
  进度和换帧次数可能因版本、硬件、时间和调度而异。未验证联网或 `nlk` 上线。

## 业务定制文件系统

在仓库根目录导入，直接向 `run(..., fs=..., assets=...)`、`native.render(...)` 或 `Host(...)`
传入对象。只改存档目录的例子：

```python
import os
from tools.spike.apk_host import MemoryVolume, app_filesystem
from tools.spike.apk_host.run import run


class WorldVolume(MemoryVolume):
    def open(self, path, mode):
        # path 是相对挂载点的 PurePosixPath，mode 不含平台标志或客端地址。
        print("world file:", path, mode)
        return super().open(path, mode)


fs = app_filesystem()
worlds = WorldVolume(capacity=64 << 20)
fs.mount("/data/files/games/com.netease/minecraftWorlds", worlds)
result = run(os.environ["NL_ENGINE_APK"], "engine", angle=os.environ["NL_ANGLE"], ticks=25, fs=fs)
print(worlds.space(), result["filesystem"])
```

- **选择后端**：[vfs.py](vfs.py) 的 `FileSystem` 按完整路径组件做最长前缀匹配。
  父卷先挂载，子卷独立计量，可用 `readonly=True` 限制写入。完全自定义时从空的
  `FileSystem()` 开始。不会回退到 Windows 文件，拒绝上跳路径、盘符、反斜杠、跨卷改名及移走挂载点。
- **实现业务卷**：实现 `Volume` 和 `File` 两个 Protocol 即可，不要求继承内存实现。
  卷根是相对路径 `.`；目录枚举返回直接子项名。后端抛 `OSError(errno.*, ...)`，
  支持按偏移读写和截断。[file_api.py](file_api.py) 负责描述符、游标、追加、stdio、目录和
  ARM64 结构布局。关闭探测时释放仍打开的文件，不接管业务卷的生命周期。
- **默认卷**：[memory_volume.py](memory_volume.py) 每次启动新建内存卷，应用、缓存、
  外部目录分别是 512、128、512 MiB，OBB 只读。上限不是预分配。按文件逻辑字节计费；
  配额不足保留原内容。删除或替换时旧句柄仍有效，最后关闭才释放其占用。默认不持久化。
  Java `calculateAvailableDiskFreeSpace` 与 native `statvfs` 同读卷的 `space()`。
  `filesystem.written` 是累计写入流量，不是配额用量；`space_queries` 是查询当时的快照。
- **替换资源来源**：[assets.py](assets.py) 的 `AssetProvider` 同时服务 NDK AAsset 和 Java 资源复制。
  `lookup` 接收相对 assets 根的路径，`tree` 返回相对请求目录的文件名和 `Source`。
  `Source.open()` 每次提供一个新的可定位二进制流。默认 APK 源只在本次运行内有效，
  不要跨会话复用依赖已关闭 ZIP 的卷；持久化后端应在 `seed` 时自行保存所需内容。
  内存实现按文件写时复制，首次写入才计入整份可写副本。样本的 132 项、约 405 MiB
  不需要整批解压。自定义后端是受信任的宿主代码，若对接真实磁盘需自行保证路径隔离。
- **验证**：不需要游戏包即可运行 `python -m unittest tools.spike.apk_host.test_vfs -v`。
  这里只模拟当前启动所需的文件接口，不是完整的 POSIX 文件系统。

### 为什么可以去 Java，但不能只换几个导出符号

1. **系统库和可选组件**：[loader.py](loader.py) 从 ZIP 加载 AArch64 ELF，按 `DT_NEEDED`
   解析包内库。常规的 ABS64、GLOB_DAT、JUMP_SLOT、RELATIVE 重定位可以把调用指向
   客端跳板。[runtime.py](runtime.py) 在跳板处处理选定的 bionic 和 NDK 接口。
   例如探测时命中了 `_ZN5tracy15StartupProfilerEv` 和 `_ZN5tracy13SetThreadNameEPKc`，
   避免启动分析线程和约百万次时钟查询。库内直接分支不经过重定位，不能用这种方式全面替换。
2. **Java 调 native**：用导出的 `Java_...` 或 `RegisterNatives` 提供的函数指针。
   本样本用 `GameActivity_initializeNativeCode` 进入，不是经典 NDK 的 `ANativeActivity_onCreate`。
3. **native 调 Java**：走 [JNI 函数表](https://docs.oracle.com/en/java/javase/21/docs/specs/jni/functions.html)，
   不是按 ELF 名称解析。[jni.py](jni.py) 提供客端 JavaVM、JNIEnv、对象句柄、类、方法 ID 和
   少量明确的回调，处理 AArch64 的可变参数。查询 ID 不代表执行 Java；未支持的方法调用明确报错。
   这验证了定向路径能不用 DEX/ART，并不说明任意 Java 业务逻辑都能省掉。

### 兼容范围和边界

- [scheduler.py](scheduler.py) 在一个 Unicorn CPU 上轮转执行，保存独立栈、TLS、errno 和寄存器。
  有限的虚拟时钟、互斥锁、条件变量和同步 UI 回调用于启动；[polling.py](polling.py) 只处理
  进程内管道和有限的 poll / epoll。网络始终离线，不访问 Windows 网络接口，不启动第三方 SDK。
- [package_info.py](package_info.py) 按样本的 DEX 契约读取 APK v1 签名块中的实际签名者证书，
  计算 [Android Signature.hashCode](https://android.googlesource.com/platform/frameworks/base/+/refs/heads/main/core/java/android/content/pm/Signature.java)
  元数据，不做签名验证。设备 ID 每次运行重新生成，不取 Windows 设备标识。
- [java_security.py](java_security.py) 通过 [cryptography 的 RSA 验签接口](https://cryptography.io/en/latest/hazmat/primitives/asymmetric/rsa/)
  处理启动时的 SHA256withRSA 调用。`signature_checks` 只记录这些调用，不代表整个 APK 已验签。
- [angle.py](angle.py) 将原生窗口映射为离屏表面。支持已用到的 RGBA 纹理、着色器、顶点缓存和
  绘制子集，客端地址不直接交给驱动。没有完整 GL、窗口输入或音频服务。
- [mappings.py](mappings.py) 分离匿名地址保留和实际页分配；8 GiB 的 PROT_NONE 请求
  不会立即消耗同等物理内存。不是文件映射实现。
- 默认使用 [Unicorn](https://www.unicorn-engine.org/)，也可选择上述 Win64 Dynarmic 后端。两者都不是整机虚拟机。
  Python 跳板、有界堆和简化的线程同步只适用于短时探测。不能从这次启动推断可玩帧率。

下一步是定位重复暂停时的异常、优化实际帧率，并验证存档持久化。
