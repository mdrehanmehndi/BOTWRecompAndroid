cmake_minimum_required(VERSION 3.22)

# libbotw_custom.a: modular Touch Controls, Direct-Touch Menus/Map, and In-Game UI Overhaul
# Built separately from upstream runtime/ so upstream v0.8.2-beta stays cleanly isolated.
add_library(botw_custom STATIC
    src/shell/bridge_impl.c
    src/shell/bench_runner.c
    src/shell/config_hot.c
    src/shell/custom_settings.c
    src/shell/menu_custom_tabs.mm
    src/shell/launcher_glass.mm
    src/shell/bps_patcher.c
    src/shell/botw_font.cpp
    src/camera/aspect_7_5_eui.c
    src/camera/camera_pov_190.c
    src/hud/direct_touch_190.c
    src/hud/custom_hud.cpp
    src/vulkan/fsr4_bridge.cpp
    src/vulkan/sgsr2/sgsr2_pass.cpp
    src/vulkan/fsr4npu/fsr412_lite.c
    src/vulkan/fsr4npu/fsr4_qnn.c
    src/vulkan/fsr4npu/fsr4npu_runner.cpp
    src/vulkan/winfg/winfg_pass.cpp
)

set_source_files_properties(
    src/shell/menu_custom_tabs.mm
    src/shell/launcher_glass.mm
    PROPERTIES
    LANGUAGE CXX
    COMPILE_OPTIONS "-xc++"
)

target_include_directories(botw_custom
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/camera
        ${CMAKE_CURRENT_SOURCE_DIR}/src/hud
        ${CMAKE_CURRENT_SOURCE_DIR}/src/shell
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan
    PRIVATE
        ${R}/runtime
        ${R}/runtime/nvn
        ${IMGUI}
        ${IMGUI}/backends
        ${DEPS}/include
        ${DEPS}/volk
        ${R}/android/common
)

target_compile_definitions(botw_custom PRIVATE
    VK_NO_PROTOTYPES
    VK_USE_PLATFORM_ANDROID_KHR
    IMGUI_IMPL_VULKAN_USE_VOLK
)

target_compile_options(botw_custom PRIVATE
    -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++17>
)

target_link_libraries(botw_custom PRIVATE SDL3 android log dl m)
