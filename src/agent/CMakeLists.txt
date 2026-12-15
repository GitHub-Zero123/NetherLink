# libnetherlink_agent.so：:agent 进程的原生核心（M1 起承载链路、GameBridge、文件仓库）。
# M0 只提供 JNI 入口与版本信息，同时让宿主 APK 带上 arm64-v8a 原生库，
# 使系统按 arm64 启动宿主进程（模拟器上需要靠这一点启用 ARM 翻译）。
add_library(netherlink_agent SHARED
    src/agent_jni.cpp
)
netherlink_target_defaults(netherlink_agent)
target_link_libraries(netherlink_agent PRIVATE NetherLink::common NetherLink::proto NetherLink::link log)
target_compile_definitions(netherlink_agent PRIVATE NETHERLINK_VERSION="${PROJECT_VERSION}")
