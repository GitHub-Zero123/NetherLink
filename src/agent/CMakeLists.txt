# libnetherlink_agent.so：:agent 进程的原生核心。
# 持有 io 线程与 RuntimeHub（游戏内运行时接入点，见 src/agent/core）；M1 起承载 PC 链路。
# 宿主 APK 带上这个 arm64-v8a 原生库，也使系统按 arm64 启动宿主进程（模拟器上需要靠这一点启用 ARM 翻译）。
add_library(netherlink_agent SHARED
    src/agent_jni.cpp
)
netherlink_target_defaults(netherlink_agent)
netherlink_android_shared_defaults(netherlink_agent)
target_link_libraries(netherlink_agent PRIVATE NetherLink::agent_core log)
target_compile_definitions(netherlink_agent PRIVATE NETHERLINK_VERSION="${PROJECT_VERSION}")
# 16 KB 内存页对齐：部分新机型（Android 15+）用 16 KB 页，4 KB 对齐的库在那里加载不了，后台服务就起不来。
# 只用于这个库：游戏进程里的 libnetherlink_game.so 保持 4 KB——游戏本体 libminecraftpe.so 本来就是 4 KB 对齐，
# 而且 x86 模拟器的 ARM 翻译（berberis）在游戏进程里加载 16 KB 对齐的库会卡死（实测）。
if(ANDROID)
    target_link_options(netherlink_agent PRIVATE "-Wl,-z,max-page-size=16384")
endif()
