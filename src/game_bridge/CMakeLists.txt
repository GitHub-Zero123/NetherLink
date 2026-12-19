# libnetherlink_game.so：在 :game 进程的游戏类加载器中加载（与 libminecraftpe.so 同一个 linker namespace），
# 把调用转发给 dev 版引擎导出的 Java_com_mojang_minecraftpe_MainActivity_nativeJsCall（游戏内 Python 桥）。
# 只依赖 NDK，不链接 NetherLink 其他库：保持游戏进程内的原生代码尽量少。
add_library(netherlink_game SHARED
    src/engine_bridge_jni.cpp
)
netherlink_target_defaults(netherlink_game)
netherlink_android_shared_defaults(netherlink_game)
target_link_libraries(netherlink_game PRIVATE log dl)
