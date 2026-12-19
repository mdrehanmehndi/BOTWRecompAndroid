cmake_minimum_required(VERSION 3.22)

# libbotw_custom.a: modular Touch Controls, Direct-Touch Menus/Map, and In-Game UI Overhaul
# Built separately from upstream runtime/ so upstream v0.8.2-beta stays cleanly isolated.
add_library(botw_custom STATIC
    src/shell/bridge_impl.c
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
    src/cloud/cloud_auth.c
    src/cloud/cloud_http.c
    src/cloud/cloud_sync.c
    src/cloud/cloud_util.c
    src/cloud/cloud_ui.mm
    src/vulkan/reshade.cpp
    third_party/reshadefx/effect_codegen_spirv.cpp
    third_party/reshadefx/effect_expression.cpp
    third_party/reshadefx/effect_lexer.cpp
    third_party/reshadefx/effect_parser_exp.cpp
    third_party/reshadefx/effect_parser_stmt.cpp
    third_party/reshadefx/effect_preprocessor.cpp
    third_party/reshadefx/effect_symbol_table.cpp
)

set_source_files_properties(
    src/shell/menu_custom_tabs.mm
    src/shell/launcher_glass.mm
    src/cloud/cloud_ui.mm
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
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cloud
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan
    PRIVATE
        ${R}/runtime
        ${R}/runtime/nvn
        ${R}/runtime/nvn/vulkan
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshadefx
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshadefx/spirv
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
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
    VMA_STATIC_VULKAN_FUNCTIONS=0
    VMA_DYNAMIC_VULKAN_FUNCTIONS=1
)

target_compile_options(botw_custom PRIVATE
    -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++17>
)

target_link_libraries(botw_custom PUBLIC z PRIVATE SDL3 log m)
