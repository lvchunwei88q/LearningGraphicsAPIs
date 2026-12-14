cmake_minimum_required(VERSION 3.25)
project(LearningGraphicsAPIs LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 源码是 UTF-8（含中文注释），不告诉 MSVC 的话在 GBK 代码页下会乱码报错
if (MSVC)
    add_compile_options(/utf-8)
endif()

# 可执行文件统一输出到 build/bin，两个 demo 共用同一个 common 静态库
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# ---------------------------------------------------------------------------
# 1. 找 Vulkan SDK（依赖 VULKAN_SDK 环境变量）
# ---------------------------------------------------------------------------
find_package(Vulkan REQUIRED)
message(STATUS "Vulkan 头文件: ${Vulkan_INCLUDE_DIR}")

# ---------------------------------------------------------------------------
# 2. 第三方库：GLFW（窗口）与 volk（Vulkan 函数加载器）
#    首次 configure 时联网克隆，之后走缓存；想完全离线可以把两个仓库拷到 third_party/
# ---------------------------------------------------------------------------
include(FetchContent)

set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG        3.5.1
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(glfw)

# volk 只有一个 .c 和一个 .h，直接拿来当静态库用，跳过它自带的 CMake（省得版本兼容问题）
FetchContent_Declare(volk
    GIT_REPOSITORY    https://github.com/zeux/volk.git
    GIT_TAG           vulkan-sdk-1.4.363.0
    GIT_SHALLOW       TRUE
    SOURCE_SUBDIR     do-not-use-cmake)
FetchContent_MakeAvailable(volk)

add_library(volk STATIC ${volk_SOURCE_DIR}/volk.c)
target_include_directories(volk PUBLIC ${volk_SOURCE_DIR} ${Vulkan_INCLUDE_DIR})
# VK_NO_PROTOTYPES：不链接 vulkan-1.lib，所有入口由 volk 运行时从 vulkan-1.dll 里取
target_compile_definitions(volk PUBLIC VK_NO_PROTOTYPES)

# ---------------------------------------------------------------------------
# 3. 着色器编译：一份 HLSL，dxc 编出 DXIL(.cso) 和 SPIR-V(.spv)
# ---------------------------------------------------------------------------
set(SHADER_OUT_DIR ${CMAKE_BINARY_DIR}/shaders)
set(SHADER_HLSL    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/triangle.hlsl)

find_program(DXC_EXECUTABLE NAMES dxc dxc.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if (NOT DXC_EXECUTABLE)
    message(FATAL_ERROR "找不到 dxc.exe：请确认 VULKAN_SDK 环境变量已设置（本项目用 Vulkan SDK 里的 dxc）")
endif()
message(STATUS "dxc: ${DXC_EXECUTABLE}")

# SPIRV=TRUE 时多加 -spirv；-fspv-entrypoint-name=main 把入口名改成 Vulkan 要求的 "main"
function(add_dxc_shader OUT_PATH STAGE ENTRY SPIRV)
    set(ARGS -T ${STAGE} -E ${ENTRY} -Fo ${OUT_PATH})
    if (SPIRV)
        list(APPEND ARGS -spirv -fspv-target-env=vulkan1.2 -fspv-entrypoint-name=main)
    endif()
    add_custom_command(
        OUTPUT  ${OUT_PATH}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_OUT_DIR}
        COMMAND ${DXC_EXECUTABLE} ${ARGS} ${SHADER_HLSL}
        DEPENDS ${SHADER_HLSL}
        COMMENT "dxc ${ENTRY}(${STAGE})${SPIRV} -> ${OUT_PATH}"
        VERBATIM)
endfunction()

set(SHADER_OUTPUTS
    ${SHADER_OUT_DIR}/triangle.vs.cso   # D3D12 用
    ${SHADER_OUT_DIR}/triangle.ps.cso
    ${SHADER_OUT_DIR}/triangle.vs.spv   # Vulkan 用
    ${SHADER_OUT_DIR}/triangle.ps.spv)

add_dxc_shader(${SHADER_OUT_DIR}/triangle.vs.cso vs_6_0 VSMain FALSE)
add_dxc_shader(${SHADER_OUT_DIR}/triangle.ps.cso ps_6_0 PSMain FALSE)
add_dxc_shader(${SHADER_OUT_DIR}/triangle.vs.spv vs_6_0 VSMain TRUE)
add_dxc_shader(${SHADER_OUT_DIR}/triangle.ps.spv ps_6_0 PSMain TRUE)

add_custom_target(shaders DEPENDS ${SHADER_OUTPUTS})

# ---------------------------------------------------------------------------
# 4. 公共代码：窗口 / 日志 / 断言 / 着色器读取 / 命令行解析
# ---------------------------------------------------------------------------
add_library(common STATIC
    common/Log.cpp
    common/Window.cpp
    common/ShaderIO.cpp
    common/AppCommon.cpp)
target_include_directories(common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(common PUBLIC glfw)

# ---------------------------------------------------------------------------
# 5. 两个可执行文件
# ---------------------------------------------------------------------------
add_executable(d3d12_demo  d3d12_demo/main.cpp)
target_link_libraries(d3d12_demo PRIVATE common d3d12 dxgi)
target_compile_definitions(d3d12_demo PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
add_dependencies(d3d12_demo shaders)

add_executable(vulkan_demo vulkan_demo/main.cpp)
target_link_libraries(vulkan_demo PRIVATE common volk)
target_compile_definitions(vulkan_demo PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
add_dependencies(vulkan_demo shaders)
