cmake_minimum_required(VERSION 3.25)

# 版本号由 vcalc 从 git 历史算出来，写在仓库根的 VERSION 里（vcalc write）
# 这里读进来交给 project()，同时传给所有目标当宏，方便程序里打印
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" PROJECT_VERSION_STRING LIMIT_COUNT 1)
string(STRIP "${PROJECT_VERSION_STRING}" PROJECT_VERSION_STRING)

project(LearningGraphicsAPIs VERSION ${PROJECT_VERSION_STRING} LANGUAGES C CXX)

message(STATUS "项目版本: ${PROJECT_VERSION}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 导出 compile_commands.json 给 clice / clangd 这类语言服务器用
# 注意：只有 Makefile / Ninja 生成器支持，Visual Studio 生成器会忽略这一项
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 构建树在 out/debug、out/release 下，不在语言服务器默认找的 <工程>/build/ 里，
# 所以 Debug 构建时再往仓库根复制一份（根目录是源文件的祖先目录，clangd 会自己找到）
if(CMAKE_EXPORT_COMPILE_COMMANDS AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_custom_target(copy_compile_commands ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_BINARY_DIR}/compile_commands.json"
                "${CMAKE_SOURCE_DIR}/compile_commands.json"
        COMMENT "复制 compile_commands.json 到仓库根（给 clice/clangd 用）"
        VERBATIM)
endif()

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
# 2. 第三方库：全部放在本地 ThirdParty/ 里，configure 不联网
#    GLFW 用官方预编译静态库（lib-vc2026），volk 只有 volk.c/volk.h 两个文件
# ---------------------------------------------------------------------------
set(THIRD_PARTY_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty)

# GLFW：官方预编译二进制。这里用 DLL 版本（glfw3dll.lib 导入 + glfw3.dll），
# 原因是官方只提供一种 CRT 配置（/MD）的库，Debug 配置用 /MDd 去链静态版会报 LNK4098；
# 改成 DLL 后两边 CRT 各自独立，没有混链问题。
add_library(glfw SHARED IMPORTED)
set_target_properties(glfw PROPERTIES
    IMPORTED_IMPLIB                "${THIRD_PARTY_DIR}/GLFW/lib/glfw3dll.lib"
    IMPORTED_LOCATION              "${THIRD_PARTY_DIR}/GLFW/bin/glfw3.dll"
    INTERFACE_INCLUDE_DIRECTORIES  "${THIRD_PARTY_DIR}/GLFW/include")

# 把 dll 拷到 exe 旁边，省得用户手动复制
function(copy_glfw_dll target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${THIRD_PARTY_DIR}/GLFW/bin/glfw3.dll"
                "$<TARGET_FILE_DIR:${target}>"
        COMMENT "复制 glfw3.dll")
endfunction()

# volk：只有一个 .c，直接编成本工程的静态库
add_library(volk STATIC "${THIRD_PARTY_DIR}/volk/volk.c")
target_include_directories(volk PUBLIC "${THIRD_PARTY_DIR}/volk" ${Vulkan_INCLUDE_DIR})
# VK_NO_PROTOTYPES：不链接 vulkan-1.lib，所有入口由 volk 运行时从 vulkan-1.dll 里取
target_compile_definitions(volk PUBLIC VK_NO_PROTOTYPES)

# ---------------------------------------------------------------------------
# 3. 着色器编译：一份 HLSL，dxc 编出 DXIL(.cso) 和 SPIR-V(.spv)
#    想加新的着色器，就用 add_shader_set(<名字>) 把 4 个产物一次注册好
# ---------------------------------------------------------------------------
set(SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shaders)
set(SHADER_OUT_DIR ${CMAKE_BINARY_DIR}/shaders)

find_program(DXC_EXECUTABLE NAMES dxc dxc.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if (NOT DXC_EXECUTABLE)
    message(FATAL_ERROR "找不到 dxc.exe：请确认 VULKAN_SDK 环境变量已设置（本项目用 Vulkan SDK 里的 dxc）")
endif()
message(STATUS "dxc: ${DXC_EXECUTABLE}")

# SPIRV=TRUE 时多加 -spirv；-fspv-entrypoint-name=main 把入口名改成 Vulkan 要求的 "main"；
# -DSPIRV_PUSH_CONSTANTS 让常量块展开成 [[vk::push_constant]]（DXIL 那边不认这个属性）
function(add_dxc_shader OUT_PATH HLSL STAGE ENTRY SPIRV)
    set(ARGS -T ${STAGE} -E ${ENTRY} -Fo ${OUT_PATH})
    if (SPIRV)
        list(APPEND ARGS -spirv -fspv-target-env=vulkan1.2 -fspv-entrypoint-name=main
             -DSPIRV_PUSH_CONSTANTS=1)
    endif()
    add_custom_command(
        OUTPUT  ${OUT_PATH}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_OUT_DIR}
        COMMAND ${DXC_EXECUTABLE} ${ARGS} ${HLSL}
        DEPENDS ${HLSL}
        COMMENT "dxc ${ENTRY}(${STAGE})${SPIRV} -> ${OUT_PATH}"
        VERBATIM)
endfunction()

# 一份 HLSL → 4 个产物（vs/ps × DXIL/SPIR-V），累积到 SHADER_OUTPUTS
set(SHADER_OUTPUTS "")
function(add_shader_set NAME HLSL)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.vs.cso ${HLSL} vs_6_0 VSMain FALSE)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.ps.cso ${HLSL} ps_6_0 PSMain FALSE)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.vs.spv ${HLSL} vs_6_0 VSMain TRUE)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.ps.spv ${HLSL} ps_6_0 PSMain TRUE)
    set(SHADER_OUTPUTS ${SHADER_OUTPUTS}
        ${SHADER_OUT_DIR}/${NAME}.vs.cso ${SHADER_OUT_DIR}/${NAME}.ps.cso
        ${SHADER_OUT_DIR}/${NAME}.vs.spv ${SHADER_OUT_DIR}/${NAME}.ps.spv
        PARENT_SCOPE)
endfunction()

add_shader_set(triangle ${SHADER_DIR}/triangle.hlsl)
add_shader_set(resource_binding ${SHADER_DIR}/resource_binding.hlsl)

add_custom_target(shaders DEPENDS ${SHADER_OUTPUTS})

# ---------------------------------------------------------------------------
# 4. 公共代码（全部在 source/ 下），分三块：
#    common        平台无关的窗口/日志/断言/着色器读取/命令行 + 共用常量
#    d3d12_common  D3D12 底座：设备、命令队列、交换链、RTV、帧槽/同步
#    vulkan_common Vulkan 底座：实例、设备、交换链、RenderPass、命令缓冲、同步
#    分开是为了让两个 demo 只拿到自己那套头文件（不然 d3d12_demo 也会被迫吃到 Vulkan 的 include）
# ---------------------------------------------------------------------------
set(SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/source)

add_library(common STATIC
    ${SOURCE_DIR}/common/Log.cpp
    ${SOURCE_DIR}/common/Window.cpp
    ${SOURCE_DIR}/common/ShaderIO.cpp
    ${SOURCE_DIR}/common/AppCommon.cpp)
target_include_directories(common PUBLIC ${SOURCE_DIR}/common)
target_link_libraries(common PUBLIC glfw)

add_library(d3d12_common STATIC ${SOURCE_DIR}/common/d3d12/D3D12Context.cpp)
target_include_directories(d3d12_common PUBLIC
    ${SOURCE_DIR}/common
    ${SOURCE_DIR}/common/d3d12)
target_link_libraries(d3d12_common PUBLIC common d3d12 dxgi)

add_library(vulkan_common STATIC ${SOURCE_DIR}/common/vulkan/VkContext.cpp)
target_include_directories(vulkan_common PUBLIC
    ${SOURCE_DIR}/common
    ${SOURCE_DIR}/common/vulkan)
target_link_libraries(vulkan_common PUBLIC common volk)

# ---------------------------------------------------------------------------
# 5. 最小三角形：设备/交换链都在上面那两个库里，这里只剩 PSO 和绘制
#    目录与资源绑定那组一致：source/min_triangle/{d3d12,vulkan}
#    可执行名仍为 d3d12_min_triangle / vulkan_min_triangle
# ---------------------------------------------------------------------------
add_executable(d3d12_min_triangle  ${SOURCE_DIR}/min_triangle/d3d12/main.cpp)
target_link_libraries(d3d12_min_triangle PRIVATE d3d12_common)
target_compile_definitions(d3d12_min_triangle PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
add_dependencies(d3d12_min_triangle shaders)
copy_glfw_dll(d3d12_min_triangle)

add_executable(vulkan_min_triangle ${SOURCE_DIR}/min_triangle/vulkan/main.cpp)
target_link_libraries(vulkan_min_triangle PRIVATE vulkan_common)
target_compile_definitions(vulkan_min_triangle PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
add_dependencies(vulkan_min_triangle shaders)
copy_glfw_dll(vulkan_min_triangle)

# ---------------------------------------------------------------------------
# 6. 资源绑定测试：每个后端两个源文件
#    main.cpp         只管 PSO / 管线 / 主循环
#    ShaderBinding.*  只管"着色器要用的资源"怎么建、怎么绑
# ---------------------------------------------------------------------------
add_executable(d3d12_resource_binding
    ${SOURCE_DIR}/resource_binding/d3d12/main.cpp
    ${SOURCE_DIR}/resource_binding/d3d12/ShaderBinding.cpp)
target_link_libraries(d3d12_resource_binding PRIVATE d3d12_common)
target_compile_definitions(d3d12_resource_binding PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
add_dependencies(d3d12_resource_binding shaders)
copy_glfw_dll(d3d12_resource_binding)

add_executable(vulkan_resource_binding
    ${SOURCE_DIR}/resource_binding/vulkan/main.cpp
    ${SOURCE_DIR}/resource_binding/vulkan/ShaderBinding.cpp)
target_link_libraries(vulkan_resource_binding PRIVATE vulkan_common)
target_compile_definitions(vulkan_resource_binding PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
add_dependencies(vulkan_resource_binding shaders)
copy_glfw_dll(vulkan_resource_binding)
