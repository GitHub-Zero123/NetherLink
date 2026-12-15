# libnetherlink_agent.so：:agent 进程的原生核心。
# 持有 io 线程与 RuntimeHub（游戏内运行时接入点，见 src/agent/core）；M1 起承载 PC 链路。
# 宿主 APK 带上这个 arm64-v8a 原生库，也使系统按 arm64 启动宿主进程（模拟器上需要靠这一点启用 ARM 翻译）。
add_library(netherlink_agent SHARED
    src/agent_jni.cpp
)
netherlink_target_defaults(netherlink_agent)
target_link_libraries(netherlink_agent PRIVATE NetherLink::agent_core log)
target_compile_definitions(netherlink_agent PRIVATE NETHERLINK_VERSION="${PROJECT_VERSION}")
