# nl_host_ui：PC 侧给人看的界面（配对窗口）。二维码编码器与平台无关；窗口只在 Windows 上构建，
# 只依赖系统组件（Direct2D、DirectWrite、DWM、WIC），不引入第三方 UI 库。
add_library(nl_host_ui STATIC src/qr_code.cpp)
if(WIN32)
    target_sources(nl_host_ui PRIVATE src/pairing_window_win32.cpp)
    target_link_libraries(nl_host_ui PRIVATE d2d1 dwrite dwmapi windowscodecs ole32 user32)
    target_compile_definitions(nl_host_ui PRIVATE UNICODE _UNICODE)
endif()
add_library(NetherLink::host_ui ALIAS nl_host_ui)
netherlink_target_defaults(nl_host_ui)
target_include_directories(nl_host_ui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(nl_host_ui PUBLIC NetherLink::common)
