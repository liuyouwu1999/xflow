cmake_minimum_required(VERSION 3.20)
project(xflow VERSION 1.0.0 LANGUAGES CXX)

# ---- 版本单一来源：tag v1.0.0.0 → -DXS_VERSION=1.0.0.0；本地不传用默认值 ----
set(XS_VERSION "" CACHE STRING "Release version override (tag without v)")
if(NOT XS_VERSION)
    set(XS_VERSION "1.0.0.0")
endif()
# RC 的 FILEVERSION 只吃数字；预发布后缀只保留在字符串版本里。
string(REGEX REPLACE "[-+].*$" "" XS_VERSION_NUMERIC "${XS_VERSION}")
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)(\\.([0-9]+))?" XS_VERSION_MATCH "${XS_VERSION_NUMERIC}")
if(NOT XS_VERSION_MATCH)
    message(FATAL_ERROR "XS_VERSION 非法：'${XS_VERSION}'（期望 1.0.0.0 或 1.0.0）")
endif()
set(XS_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(XS_VERSION_MINOR "${CMAKE_MATCH_2}")
set(XS_VERSION_PATCH "${CMAKE_MATCH_3}")
if("${CMAKE_MATCH_5}" STREQUAL "")
    set(XS_VERSION_BUILD "0")
else()
    set(XS_VERSION_BUILD "${CMAKE_MATCH_5}")
endif()
set(XS_VERSION_FULL "${XS_VERSION}")

if(WIN32)
    enable_language(RC)
endif()

# MSVC CRT 安全告警全局关闭：录制/回放用可移植 stdio（fopen_s 是 MSVC 扩展）
add_compile_definitions(_CRT_SECURE_NO_WARNINGS)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- 源码发现：递归 glob = tools/build_local.py 同一规则（源码即真相，不维护两份清单）----
file(GLOB_RECURSE XS_ENGINE_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)

# ---- 着色器：dxc → .cso → 字节码头文件（tools/bin2h.py）。shaders/ 为空时整段空操作。----
file(GLOB XS_SHADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.hlsl)
set(XS_GENERATED_DIR ${CMAKE_BINARY_DIR}/generated)
set(XS_SHADER_HEADERS "")
if (XS_SHADERS)
    # dxc 发现：显式 DXC_DIR → 标准安装路径 glob（runner 的 WindowsSdkDir 环境变量
    # 在裸 shell 步骤里可能为空，不能依赖）
    file(GLOB XS_SDK_BINS
        "C:/Program Files (x86)/Windows Kits/10/bin/*"
        "C:/Program Files (x86)/Windows Kits/11/bin/*"
        "$ENV{WindowsSdkDir}bin/*")
    find_program(XS_FXC
        NAMES fxc
        PATHS ${XS_SDK_BINS}
        PATH_SUFFIXES x64)
    if (NOT XS_FXC)
        message(FATAL_ERROR
            "engine/shaders 下有 .hlsl 但找不到 fxc.exe（Windows SDK 自带）")
    endif()
    message(STATUS "fxc: ${XS_FXC}")
    # 全部着色器均为 compute（synth/rcas/dedup_stats），入口统一 main。
    foreach(XS_HLSL ${XS_SHADERS})
        get_filename_component(XS_NAME ${XS_HLSL} NAME_WE)
        set(XS_CSO ${XS_GENERATED_DIR}/shaders/${XS_NAME}.cso)
        set(XS_HDR  ${XS_GENERATED_DIR}/shaders/${XS_NAME}.h)
        add_custom_command(
            OUTPUT ${XS_HDR}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${XS_GENERATED_DIR}/shaders
            # cs_5_0 DXBC：架构偏差 #3（合成 D3D11 compute，SM5 动态资源数组）
            COMMAND ${XS_FXC} -nologo -T cs_5_0 -E main -Fo ${XS_CSO} ${XS_HLSL}
            COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/../tools/bin2h.py
                    ${XS_CSO} ${XS_HDR} ${XS_NAME}
            DEPENDS ${XS_HLSL}
            VERBATIM)
        list(APPEND XS_SHADER_HEADERS ${XS_HDR})
    endforeach()
endif()

add_executable(xstreaming-engine ${XS_ENGINE_SOURCES} ${XS_SHADER_HEADERS})
# 命名：产物 xflow.exe = 用户入口（启动器）；xstreaming-engine.exe = 引擎，由启动器/更新器按名字拉起。
set_target_properties(xstreaming-engine PROPERTIES OUTPUT_NAME "xstreaming-engine")

if(WIN32)
    # 用户入口：GUI 子系统，双击不弹控制台；只负责隐藏启动 PowerShell 跑 app\start.ps1 后退出。
    add_executable(xflow-launcher WIN32
        ${CMAKE_CURRENT_SOURCE_DIR}/launcher/main.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/launcher/launcher.rc)
    set_target_properties(xflow-launcher PROPERTIES
        OUTPUT_NAME "xflow")
    target_compile_definitions(xflow-launcher PRIVATE UNICODE _UNICODE)
    if (MSVC)
        target_compile_options(xflow-launcher PRIVATE /W4 /WX)
    else()
        target_compile_options(xflow-launcher PRIVATE -Wall -Wextra -Werror)
    endif()
    target_link_libraries(xflow-launcher PRIVATE user32)

    set(XS_RC_DESCRIPTION "XFlow engine")
    set(XS_RC_INTERNAL_NAME "xstreaming-engine")
    set(XS_RC_ORIGINAL_FILENAME "xstreaming-engine.exe")
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/version.rc.in
        ${CMAKE_CURRENT_BINARY_DIR}/version-engine.rc
        @ONLY)
    target_sources(xstreaming-engine PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/version-engine.rc)

    set(XS_RC_DESCRIPTION "XFlow launcher")
    set(XS_RC_INTERNAL_NAME "xflow")
    set(XS_RC_ORIGINAL_FILENAME "xflow.exe")
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/version.rc.in
        ${CMAKE_CURRENT_BINARY_DIR}/version-launcher.rc
        @ONLY)
    target_sources(xflow-launcher PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/version-launcher.rc)
endif()

target_include_directories(xstreaming-engine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${XS_GENERATED_DIR})

target_compile_definitions(xstreaming-engine PRIVATE
    UNICODE _UNICODE
    XS_VERSION="${XS_VERSION}")
# 平台宏强制 include（唯一权威定义点）
if (MSVC)
    target_compile_options(xstreaming-engine PRIVATE
        /FI"${CMAKE_CURRENT_SOURCE_DIR}/src/common/platform.h")
else()
    target_compile_options(xstreaming-engine PRIVATE
        -include "${CMAKE_CURRENT_SOURCE_DIR}/src/common/platform.h")
endif()

if (MSVC)
    target_compile_options(xstreaming-engine PRIVATE /W4 /WX)
else()
    target_compile_options(xstreaming-engine PRIVATE -Wall -Wextra -Werror)
endif()

# 运行时按需加载的系统库（全集；多链无妨，少链必炸）
target_link_libraries(xstreaming-engine PRIVATE
    user32 gdi32 dxgi d3d11 d3d12 advapi32 dwmapi winmm avrt ole32 oleaut32)

# ---- 单测 ----
enable_testing()
add_executable(engine-tests tests/test_main.cpp)
target_include_directories(engine-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(engine-tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if (MSVC)
    target_compile_options(engine-tests PRIVATE /W4 /WX)
else()
    target_compile_options(engine-tests PRIVATE -Wall -Wextra -Werror)
endif()
add_test(NAME unit COMMAND engine-tests)
