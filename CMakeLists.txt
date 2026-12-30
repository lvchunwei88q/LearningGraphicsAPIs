cmake_minimum_required(VERSION 3.25)

# 版本号由 vcalc 根据 git 历史计算并写到仓库根目录的 VERSION（vcalc write）。
# 在这里读取它并传给 project()；同时以宏的形式暴露给所有目标，供程序打印。
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" PROJECT_VERSION_STRING LIMIT_COUNT 1)
string(STRIP "${PROJECT_VERSION_STRING}" PROJECT_VERSION_STRING)

project(LearningGraphicsAPIs VERSION ${PROJECT_VERSION_STRING} LANGUAGES C CXX)

message(STATUS "Project version: ${PROJECT_VERSION}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 为 clice / clangd 这类语言服务器导出 compile_commands.json。
# 注意：只有 Makefile / Ninja 生成器支持它；Visual Studio 生成器会忽略。
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 构建树位于 out/debug 和 out/release，不在语言服务器默认查找的 <project>/build/ 位置，
# 所以 Debug 构建还会复制一份到仓库根目录（根目录是源文件的祖先，clangd 自己就能找到）。
if(CMAKE_EXPORT_COMPILE_COMMANDS AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_custom_target(copy_compile_commands ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_BINARY_DIR}/compile_commands.json"
                "${CMAKE_SOURCE_DIR}/compile_commands.json"
        COMMENT "Copy compile_commands.json to the repository root (for clice/clangd)"
        VERBATIM)
endif()

# 源码是 UTF-8 的（包括注释）；不告诉 MSVC 的话，GBK 代码页会把它们弄乱甚至报错。
if (MSVC)
    add_compile_options(/utf-8)
endif()

# 可执行文件输出到 build/bin；两个 demo 共用同一个 common 静态库。
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# ---------------------------------------------------------------------------
# 1. 定位 Vulkan SDK（依赖 VULKAN_SDK 环境变量）
# ---------------------------------------------------------------------------
find_package(Vulkan REQUIRED)
message(STATUS "Vulkan headers: ${Vulkan_INCLUDE_DIR}")

# ---------------------------------------------------------------------------
# 2. 第三方库：全部放在本地 ThirdParty/ 里，配置时不需要联网。
#    GLFW 用官方预编译二进制（lib-vc2026）；volk 就是 volk.c/volk.h。
# ---------------------------------------------------------------------------
set(THIRD_PARTY_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty)

# GLFW：官方预编译二进制。这里用 DLL 版本（glfw3dll.lib 导入库 + glfw3.dll），
# 因为官方库只有一种 CRT 口味（/MD），从 Debug 配置（/MDd）链接静态库会报 LNK4098。
# 用 DLL 的话两边的 CRT 各自独立，不会有混用 CRT 的链接错误。
add_library(glfw SHARED IMPORTED)
set_target_properties(glfw PROPERTIES
    IMPORTED_IMPLIB                "${THIRD_PARTY_DIR}/GLFW/lib/glfw3dll.lib"
    IMPORTED_LOCATION              "${THIRD_PARTY_DIR}/GLFW/bin/glfw3.dll"
    INTERFACE_INCLUDE_DIRECTORIES  "${THIRD_PARTY_DIR}/GLFW/include")

# 把 DLL 拷到可执行文件旁边，用户就不用手动复制了。
function(copy_glfw_dll target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${THIRD_PARTY_DIR}/GLFW/bin/glfw3.dll"
                "$<TARGET_FILE_DIR:${target}>"
        COMMENT "Copy glfw3.dll")
endfunction()

# volk：单个 .c 文件，直接作为本项目的静态库编译。
add_library(volk STATIC "${THIRD_PARTY_DIR}/volk/volk.c")
target_include_directories(volk PUBLIC "${THIRD_PARTY_DIR}/volk" ${Vulkan_INCLUDE_DIR})
# VK_NO_PROTOTYPES：不链接 vulkan-1.lib；所有入口点都由 volk 在运行时从 vulkan-1.dll 取出。
target_compile_definitions(volk PUBLIC VK_NO_PROTOTYPES)

# ---------------------------------------------------------------------------
# 3. 着色器编译：一份 HLSL 源码，dxc 同时产出 DXIL（.cso）和 SPIR-V（.spv）。
#    要新增着色器，调用 add_shader_set(<name>) 一次注册全部 4 个产物。
# ---------------------------------------------------------------------------
set(SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shaders)
set(SHADER_OUT_DIR ${CMAKE_BINARY_DIR}/shaders)

find_program(DXC_EXECUTABLE NAMES dxc dxc.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if (NOT DXC_EXECUTABLE)
    message(FATAL_ERROR "dxc.exe not found: make sure the VULKAN_SDK environment variable is set (this project uses the dxc from the Vulkan SDK)")
endif()
message(STATUS "dxc: ${DXC_EXECUTABLE}")

# SPIRV=TRUE 时追加 -spirv；-fspv-entrypoint-name=main 把入口点改名成 Vulkan 要求的 "main"；
# -DSPIRV_PUSH_CONSTANTS 把常量块展开成 [[vk::push_constant]]（DXIL 编译器不接受那个属性）。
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

# 一份 HLSL 源码 -> 4 个产物（vs/ps x DXIL/SPIR-V），累积到 SHADER_OUTPUTS。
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

# 计算着色器集：一份 HLSL 源码 -> cs.cso + cs.spv（入口 CSMain，profile cs_6_0）。
# 现有的 add_shader_set 只认识 VSMain/PSMain 这对图形着色器，所以纯计算 demo 需要这个
# 小兄弟；在下面通过 add_graphics_demo(... COMPUTE_SHADER_SET ... COMPUTE_HLSL ...) 注册它。
# 它和 add_shader_set 一样往 SHADER_OUTPUTS 里追加。
function(add_compute_shader_set NAME HLSL)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.cs.cso ${HLSL} cs_6_0 CSMain FALSE)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.cs.spv ${HLSL} cs_6_0 CSMain TRUE)
    set(SHADER_OUTPUTS ${SHADER_OUTPUTS}
        ${SHADER_OUT_DIR}/${NAME}.cs.cso ${SHADER_OUT_DIR}/${NAME}.cs.spv
        PARENT_SCOPE)
endfunction()

# 着色器集在下面和对应的 demo 对（add_graphics_demo）一起注册，这样同一个 demo 的 HLSL 源码
# 和它的两个可执行文件都放在同一个地方。

# ---------------------------------------------------------------------------
# 4. 共享代码（全部在 source/ 下），分三部分：
#    common        平台无关的窗口/日志/断言/着色器 IO/命令行 + 共享常量
#    d3d12_common  D3D12 地基：设备、命令队列、交换链、RTV、帧槽/同步
#    vulkan_common Vulkan 地基：instance、设备、交换链、render pass、命令缓冲、同步
#    这样拆分让每个 demo 只依赖自己那套头文件（否则 d3d12_demo 也会被迫包含 Vulkan 头文件）。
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
# 5. demo 对：每个 demo 结构都一样 ——
#      source/<demo>/d3d12/   + source/<demo>/vulkan/   + shaders/<shader>.hlsl
#    并编成两个可执行文件 d3d12_<demo> 和 vulkan_<demo>。
#    add_graphics_demo() 一次调用就注册着色器集和两个目标，所以新增示例只需要写它的源码，
#    并在这个文件末尾加一次调用。
#    （实际的 demo -> 着色器映射可能和目录名不同，比如 min_triangle 用的是 `triangle` 着色器集；
#    两个目标名仍然是 d3d12_<demo> / vulkan_<demo>。）
#    有两个渲染 pass 的 demo 可以用 EXTRA_SHADER_SET + EXTRA_HLSL 注册第二套着色器
#    （比如 render_to_texture：场景 pass + 呈现 pass）；两套都会编译并像主集一样加入 SHADER_OUTPUTS。
#    纯计算 demo（自己没有 VS/PS）用 COMPUTE_SHADER_SET + COMPUTE_HLSL 代替 SHADER_SET + HLSL；
#    存在哪一对就调用 add_shader_set / add_compute_shader_set。（compute_shader 的
#    COMPUTE_SHADER_SET 配合前面已编译的共享 render_to_texture_present VS/PS，所以这里只注册
#    自己的 .cs 集。）
#    原样复用别的 demo 着色器产物的 demo（比如 resize_swapchain_rebuild 加载 depth_test.{vs,ps}.cso）
#    声明 REUSE_SHADER_SET <name> 而不给 SHADER_SET/HLSL：不编译新东西，共享的 `shaders` 目标
#    已经为拥有它的 demo 构建了这些产物。
# ---------------------------------------------------------------------------
set(GRAPHICS_DEMO_TARGETS "")

function(add_graphics_demo DEMO)
    cmake_parse_arguments(ARG ""
        "SHADER_SET;HLSL;EXTRA_SHADER_SET;EXTRA_HLSL;COMPUTE_SHADER_SET;COMPUTE_HLSL;REUSE_SHADER_SET"
        "D3D12_SOURCES;VULKAN_SOURCES" ${ARGN})
    if (ARG_HLSL AND NOT ARG_SHADER_SET)
        message(FATAL_ERROR "add_graphics_demo(${DEMO}): HLSL requires SHADER_SET")
    endif()
    if (ARG_SHADER_SET AND NOT ARG_HLSL)
        message(FATAL_ERROR "add_graphics_demo(${DEMO}): SHADER_SET requires HLSL")
    endif()
    if ((ARG_EXTRA_SHADER_SET AND NOT ARG_EXTRA_HLSL) OR (ARG_EXTRA_HLSL AND NOT ARG_EXTRA_SHADER_SET))
        message(FATAL_ERROR "add_graphics_demo(${DEMO}): EXTRA_SHADER_SET and EXTRA_HLSL must be given together")
    endif()
    if (ARG_COMPUTE_HLSL AND NOT ARG_COMPUTE_SHADER_SET)
        message(FATAL_ERROR "add_graphics_demo(${DEMO}): COMPUTE_HLSL requires COMPUTE_SHADER_SET")
    endif()
    if (ARG_COMPUTE_SHADER_SET AND NOT ARG_COMPUTE_HLSL)
        message(FATAL_ERROR "add_graphics_demo(${DEMO}): COMPUTE_SHADER_SET requires COMPUTE_HLSL")
    endif()
    if (ARG_REUSE_SHADER_SET AND (ARG_SHADER_SET OR ARG_EXTRA_SHADER_SET OR ARG_COMPUTE_SHADER_SET))
        message(FATAL_ERROR "add_graphics_demo(${DEMO}): REUSE_SHADER_SET cannot be combined with SHADER_SET/EXTRA_SHADER_SET/COMPUTE_SHADER_SET")
    endif()
    if (NOT ARG_SHADER_SET AND NOT ARG_COMPUTE_SHADER_SET AND NOT ARG_REUSE_SHADER_SET)
        message(FATAL_ERROR "add_graphics_demo(${DEMO}) requires SHADER_SET+HLSL and/or COMPUTE_SHADER_SET+COMPUTE_HLSL (or REUSE_SHADER_SET to reuse an existing shader set)")
    endif()
    if (NOT ARG_D3D12_SOURCES OR NOT ARG_VULKAN_SOURCES)
        message(FATAL_ERROR "add_graphics_demo(${DEMO}) requires D3D12_SOURCES and VULKAN_SOURCES")
    endif()

    # 把每份 HLSL 源码编译成 <SHADER_SET>.{vs,ps}.{cso,spv}（计算则是 <NAME>.cs.{cso,spv}）；
    # add_shader_set / add_compute_shader_set 会往 SHADER_OUTPUTS 追加，所以把累积的列表转发到
    # 我们的父作用域（顶层列表）。
    if (ARG_SHADER_SET)
        add_shader_set(${ARG_SHADER_SET} ${ARG_HLSL})
    endif()
    if (ARG_EXTRA_SHADER_SET)
        add_shader_set(${ARG_EXTRA_SHADER_SET} ${ARG_EXTRA_HLSL})
    endif()
    if (ARG_COMPUTE_SHADER_SET)
        add_compute_shader_set(${ARG_COMPUTE_SHADER_SET} ${ARG_COMPUTE_HLSL})
    endif()
    set(SHADER_OUTPUTS ${SHADER_OUTPUTS} PARENT_SCOPE)

    add_executable(d3d12_${DEMO} ${ARG_D3D12_SOURCES})
    target_link_libraries(d3d12_${DEMO} PRIVATE d3d12_common)
    target_compile_definitions(d3d12_${DEMO} PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
    copy_glfw_dll(d3d12_${DEMO})

    add_executable(vulkan_${DEMO} ${ARG_VULKAN_SOURCES})
    target_link_libraries(vulkan_${DEMO} PRIVATE vulkan_common)
    target_compile_definitions(vulkan_${DEMO} PRIVATE SHADER_DIR="${SHADER_OUT_DIR}")
    copy_glfw_dll(vulkan_${DEMO})

    # `shaders` 目标在所有 demo 调用之后才创建（它的 DEPENDS 列表需要全部着色器产物）；
    # 记住这些目标，到时候把依赖挂上去。
    set(GRAPHICS_DEMO_TARGETS ${GRAPHICS_DEMO_TARGETS} d3d12_${DEMO} vulkan_${DEMO} PARENT_SCOPE)
endfunction()

# 最小三角形：根签名/管线布局 + PSO + 画一个三角形。
add_graphics_demo(min_triangle
    SHADER_SET triangle
    HLSL ${SHADER_DIR}/triangle.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/min_triangle/d3d12/main.cpp
        ${SOURCE_DIR}/min_triangle/d3d12/TriangleDemo.h
    VULKAN_SOURCES
        ${SOURCE_DIR}/min_triangle/vulkan/main.cpp
        ${SOURCE_DIR}/min_triangle/vulkan/TriangleDemo.h)

# 资源绑定测试：顶点缓冲 + 逐帧常量 + 描述符表/描述符集。
# ShaderBinding.* 负责资源，ResourceBindingDemo.h 负责管线和逐帧录制。
add_graphics_demo(resource_binding
    SHADER_SET resource_binding
    HLSL ${SHADER_DIR}/resource_binding.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/resource_binding/d3d12/main.cpp
        ${SOURCE_DIR}/resource_binding/d3d12/ResourceBindingDemo.h
        ${SOURCE_DIR}/resource_binding/d3d12/ShaderBinding.cpp
    VULKAN_SOURCES
        ${SOURCE_DIR}/resource_binding/vulkan/main.cpp
        ${SOURCE_DIR}/resource_binding/vulkan/ResourceBindingDemo.h
        ${SOURCE_DIR}/resource_binding/vulkan/ShaderBinding.cpp)

# 深度测试：带 D32_FLOAT 深度缓冲、背面剔除和 MVP 常量的旋转 3D 立方体。
# 共享的 HLSL 是 shaders/depth_test.hlsl；Vulkan 源码位于 source/depth_test/vulkan/*
#（Vulkan 侧）。在它们存在之前，生成的占位 main 让 vulkan_depth_test 目标保持可构建；
# 一旦 source/depth_test/vulkan/main.cpp 出现，重新配置（build.bat）会自动换入真实源码，
# 所以 Vulkan demo 落地时不需要改这个文件。
set(DEPTH_TEST_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/depth_test/vulkan/main.cpp)
    file(GLOB DEPTH_TEST_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/depth_test/vulkan/*.cpp
        ${SOURCE_DIR}/depth_test/vulkan/*.h)
else()
    set(DEPTH_TEST_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/depth_test_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${DEPTH_TEST_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/depth_test/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_depth_test target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(DEPTH_TEST_VULKAN_SOURCES ${DEPTH_TEST_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(depth_test
    SHADER_SET depth_test
    HLSL ${SHADER_DIR}/depth_test.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/depth_test/d3d12/main.cpp
        ${SOURCE_DIR}/depth_test/d3d12/DepthTestDemo.h
    VULKAN_SOURCES
        ${DEPTH_TEST_VULKAN_SOURCES})

# 纹理采样：带程序生成的 64x64 RGBA8 纹理、暂存上传、SRV 和 LINEAR+WRAP 采样器的旋转立方体。
# 共享的 HLSL 是 shaders/texture_sampling.hlsl；Vulkan 源码位于 source/texture_sampling/vulkan/*。
# 和 depth_test 一样的占位模式：在那个目录有 main.cpp 之前，生成的桩让 vulkan_texture_sampling
# 可链接；一旦源码存在，重新配置（build.bat）会换入真实源码，不用改这个文件。
set(TEXTURE_SAMPLING_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/texture_sampling/vulkan/main.cpp)
    file(GLOB TEXTURE_SAMPLING_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/texture_sampling/vulkan/*.cpp
        ${SOURCE_DIR}/texture_sampling/vulkan/*.h)
else()
    set(TEXTURE_SAMPLING_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/texture_sampling_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${TEXTURE_SAMPLING_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/texture_sampling/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_texture_sampling target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(TEXTURE_SAMPLING_VULKAN_SOURCES ${TEXTURE_SAMPLING_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(texture_sampling
    SHADER_SET texture_sampling
    HLSL ${SHADER_DIR}/texture_sampling.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/texture_sampling/d3d12/main.cpp
        ${SOURCE_DIR}/texture_sampling/d3d12/TextureSamplingResources.h
        ${SOURCE_DIR}/texture_sampling/d3d12/TextureSamplingDemo.h
    VULKAN_SOURCES
        ${TEXTURE_SAMPLING_VULKAN_SOURCES})

# 实例化：一次 DrawIndexedInstanced(36, 125) 画出 5x5x5 的立方体网格；逐实例的 float4x4 模型矩阵
# + 颜色放在 80 字节的实例缓冲里，绑定为输入槽 1（步进率 1），而单个 RotateY 矩阵用 128 字节的
# b0 常量让整个阵列旋转。
# 共享的 HLSL 是 shaders/instancing.hlsl；Vulkan 源码位于 source/instancing/vulkan/*。
# 和 depth_test/texture_sampling 一样的占位模式：在那个目录有 main.cpp 之前，生成的桩让
# vulkan_instancing 可链接；一旦源码存在，重新配置（build.bat）会换入真实源码，不用改这个文件。
set(INSTANCING_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/instancing/vulkan/main.cpp)
    file(GLOB INSTANCING_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/instancing/vulkan/*.cpp
        ${SOURCE_DIR}/instancing/vulkan/*.h)
else()
    set(INSTANCING_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/instancing_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${INSTANCING_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/instancing/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_instancing target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(INSTANCING_VULKAN_SOURCES ${INSTANCING_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(instancing
    SHADER_SET instancing
    HLSL ${SHADER_DIR}/instancing.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/instancing/d3d12/main.cpp
        ${SOURCE_DIR}/instancing/d3d12/InstancingResources.h
        ${SOURCE_DIR}/instancing/d3d12/InstancingDemo.h
    VULKAN_SOURCES
        ${INSTANCING_VULKAN_SOURCES})

# 渲染到纹理：每帧两个 pass。Pass 1 把旋转立方体（和 depth_test 同样的顶点和 mvp）画进一张离屏
# RGBA8_UNORM 纹理，配自己的 D32_FLOAT 深度；pass 2 用 SV_VertexID 画一个全屏三角形，采样离屏
# 纹理并写到后备缓冲。两套着色器集（scene + present），因为两个 pass 的入口点、输入布局和资源
# 绑定都不同：
#   shaders/render_to_texture_scene.hlsl   （VSMain/PSMain：pos+color + mvp -> 离屏色带）
#   shaders/render_to_texture_present.hlsl （VSMain/PSMain：SV_VertexID 全屏三角形 + 采样器）
# Vulkan 源码位于 source/render_to_texture/vulkan/*。和其他示例相同的占位模式：
# 在该目录有 main.cpp 之前，生成的占位符保证 vulkan_render_to_texture
# 可链接；一旦源码存在，重新配置（build.bat）会换入真实源码。
set(RENDER_TO_TEXTURE_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/render_to_texture/vulkan/main.cpp)
    file(GLOB RENDER_TO_TEXTURE_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/render_to_texture/vulkan/*.cpp
        ${SOURCE_DIR}/render_to_texture/vulkan/*.h)
else()
    set(RENDER_TO_TEXTURE_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/render_to_texture_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${RENDER_TO_TEXTURE_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/render_to_texture/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_render_to_texture target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(RENDER_TO_TEXTURE_VULKAN_SOURCES ${RENDER_TO_TEXTURE_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(render_to_texture
    SHADER_SET render_to_texture_scene
    HLSL ${SHADER_DIR}/render_to_texture_scene.hlsl
    EXTRA_SHADER_SET render_to_texture_present
    EXTRA_HLSL ${SHADER_DIR}/render_to_texture_present.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/render_to_texture/d3d12/main.cpp
        ${SOURCE_DIR}/render_to_texture/d3d12/RenderToTextureResources.h
        ${SOURCE_DIR}/render_to_texture/d3d12/RenderToTextureDemo.h
    VULKAN_SOURCES
        ${RENDER_TO_TEXTURE_VULKAN_SOURCES})

# 计算着色器：compute_plasma.hlsl 填充一张 RGBA8_UNORM 1280x720 的 UAV 纹理（b0 16 字节常量
# time/width/height + u0 存储图像；每组 8x8 线程 -> 160x90 的 dispatch），然后由 render_to_texture
# 里同一个 present pass（shaders/render_to_texture_present.hlsl + POINT/CLAMP 采样器）把它画到
# 后备缓冲：每帧 1 次 Dispatch + 1 次 DrawInstanced(3,1)，没有几何体。
# compute_plasma 是纯计算着色器集（cs_6_0 -> out/debug/shaders/compute_plasma.cs.{cso,spv}）；
# present 的 VS/PS 是已注册的 render_to_texture_present 集——下面的 `shaders` 目标会为每个 demo
# 构建全部产物，所以 compute_shader 原样复用它们，不需要拷贝。
# Vulkan 源码位于 source/compute_shader/vulkan/*。和其他 demo 一样的占位模式：在那个目录有
# main.cpp 之前，生成的桩让 vulkan_compute_shader 可链接；一旦源码存在，重新配置（build.bat）
# 会换入真实源码。
set(COMPUTE_SHADER_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/compute_shader/vulkan/main.cpp)
    file(GLOB COMPUTE_SHADER_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/compute_shader/vulkan/*.cpp
        ${SOURCE_DIR}/compute_shader/vulkan/*.h)
else()
    set(COMPUTE_SHADER_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/compute_shader_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${COMPUTE_SHADER_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/compute_shader/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_compute_shader target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(COMPUTE_SHADER_VULKAN_SOURCES ${COMPUTE_SHADER_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(compute_shader
    COMPUTE_SHADER_SET compute_plasma
    COMPUTE_HLSL ${SHADER_DIR}/compute_plasma.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/compute_shader/d3d12/main.cpp
        ${SOURCE_DIR}/compute_shader/d3d12/ComputeShaderResources.h
        ${SOURCE_DIR}/compute_shader/d3d12/ComputeShaderDemo.h
    VULKAN_SOURCES
        ${COMPUTE_SHADER_VULKAN_SOURCES})

# 混合 + MSAA：一对共享着色器（shaders/blending_msaa.hlsl，VertexPCA 的 POSITION+COLOR float4）
# 驱动两个 PSO：先画不透明立方体（混合关、深度 LESS + 全写、剔除背面），再画 5 个半透明四边形
#（混合 SRC_ALPHA/INV_SRC_ALPHA + ADD、深度 LESS + 写 0、不剔除），从远到近画。
# 所有东西先渲染进 4x MSAA RGBA8_UNORM 颜色 + D32_FLOAT 深度目标，再用 ResolveSubresource
# 加显式转换屏障解析到单采样的后备缓冲。
# Vulkan 源码位于 source/blending_msaa/vulkan/*。和其他 demo 一样的占位模式：在那个目录有
# main.cpp 之前，生成的桩让 vulkan_blending_msaa 可链接；
# 重新配置（build.bat）后一旦真实源文件存在就会换入。
set(BLENDING_MSAA_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/blending_msaa/vulkan/main.cpp)
    file(GLOB BLENDING_MSAA_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/blending_msaa/vulkan/*.cpp
        ${SOURCE_DIR}/blending_msaa/vulkan/*.h)
else()
    set(BLENDING_MSAA_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/blending_msaa_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${BLENDING_MSAA_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/blending_msaa/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_blending_msaa target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(BLENDING_MSAA_VULKAN_SOURCES ${BLENDING_MSAA_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(blending_msaa
    SHADER_SET blending_msaa
    HLSL ${SHADER_DIR}/blending_msaa.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/blending_msaa/d3d12/main.cpp
        ${SOURCE_DIR}/blending_msaa/d3d12/BlendingMsaaResources.h
        ${SOURCE_DIR}/blending_msaa/d3d12/BlendingMsaaDemo.h
    VULKAN_SOURCES
        ${BLENDING_MSAA_VULKAN_SOURCES})

# 缩放 + 交换链重建：把 depth_test 的旋转立方体渲染到可缩放窗口里。缩放时
#（WM_EXITSIZEMOVE 或脚本化的 --resize-test）Context::Resize 等 GPU、释放 RTV 堆/后台缓冲、
# 调用 ResizeBuffers、重新取后台缓冲并重建 RTV；demo 重建自己的 D32_FLOAT 深度缓冲 + DSV，
# 并用新尺寸设置视口/裁剪矩形/投影。
# PSO 和着色器与尺寸无关：它原样复用已有的 depth_test 着色器产物
#（SHADER_DIR/depth_test.{vs,ps}.cso），所以不编译新的着色器集（REUSE_SHADER_SET）。
# Vulkan 源码位于 source/resize_swapchain_rebuild/vulkan/*。和其他 demo 一样的占位模式：
# 在那个目录有 main.cpp 之前，生成的桩让 vulkan_resize_swapchain_rebuild 可链接；
# 一旦源码存在，重新配置（build.bat）会换入真实源码。
set(RESIZE_SWAPCHAIN_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/resize_swapchain_rebuild/vulkan/main.cpp)
    file(GLOB RESIZE_SWAPCHAIN_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/resize_swapchain_rebuild/vulkan/*.cpp
        ${SOURCE_DIR}/resize_swapchain_rebuild/vulkan/*.h)
else()
    set(RESIZE_SWAPCHAIN_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/resize_swapchain_rebuild_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${RESIZE_SWAPCHAIN_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/resize_swapchain_rebuild/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_resize_swapchain_rebuild target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(RESIZE_SWAPCHAIN_VULKAN_SOURCES ${RESIZE_SWAPCHAIN_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(resize_swapchain_rebuild
    REUSE_SHADER_SET depth_test
    D3D12_SOURCES
        ${SOURCE_DIR}/resize_swapchain_rebuild/d3d12/main.cpp
        ${SOURCE_DIR}/resize_swapchain_rebuild/d3d12/ResizeSwapchainResources.h
        ${SOURCE_DIR}/resize_swapchain_rebuild/d3d12/ResizeSwapchainDemo.h
    VULKAN_SOURCES
        ${RESIZE_SWAPCHAIN_VULKAN_SOURCES})

# 计算缓冲回读：UPLOAD 堆的 StructuredBuffer 里放确定性的 1024 x float4 输入；一个计算 pass
#（shaders/compute_readback.hlsl，[numthreads(64,1,1)]，每线程 8 个元素 -> Dispatch(2,1,1)，
# out = in * 2.0 + float4(1,2,3,4)）写入 DEFAULT 堆的 RWStructuredBuffer；UAV 屏障 +
# CopyBufferRegion 把它拷到 READBACK 堆的缓冲；Map()/Unmap() 之前等 fence；CPU 把 1024 个元素
# 和 common::ComputeReadbackExpected() 以容差 0 比较。--expect-failure 让着色器省掉最后一个元素
# X 通道上的 +1，校验必须抓住这处不匹配并返回非零退出码（负向对照）。呈现是一个很小的全屏三角形
# PSO（shaders/compute_readback_present.hlsl），把已校验的输出缓冲画成 32x32 的色块，这样
# --screenshot/--self-test 能拿到真实像素。
# Vulkan 源码位于 source/compute_buffer_readback/vulkan/*。和其他 demo 一样的占位模式：
# 在那个目录有 main.cpp 之前，生成的桩让 vulkan_compute_buffer_readback 可链接；
# 一旦源码存在，重新配置（build.bat）会换入真实源码。
set(COMPUTE_BUFFER_READBACK_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/compute_buffer_readback/vulkan/main.cpp)
    file(GLOB COMPUTE_BUFFER_READBACK_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/compute_buffer_readback/vulkan/*.cpp
        ${SOURCE_DIR}/compute_buffer_readback/vulkan/*.h)
else()
    set(COMPUTE_BUFFER_READBACK_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/compute_buffer_readback_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${COMPUTE_BUFFER_READBACK_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/compute_buffer_readback/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_compute_buffer_readback target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(COMPUTE_BUFFER_READBACK_VULKAN_SOURCES ${COMPUTE_BUFFER_READBACK_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(compute_buffer_readback
    SHADER_SET compute_readback_present
    HLSL ${SHADER_DIR}/compute_readback_present.hlsl
    COMPUTE_SHADER_SET compute_readback
    COMPUTE_HLSL ${SHADER_DIR}/compute_readback.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/compute_buffer_readback/d3d12/main.cpp
        ${SOURCE_DIR}/compute_buffer_readback/d3d12/ComputeBufferReadbackResources.h
        ${SOURCE_DIR}/compute_buffer_readback/d3d12/ComputeBufferReadbackDemo.h
    VULKAN_SOURCES
        ${COMPUTE_BUFFER_READBACK_VULKAN_SOURCES})

# 阴影贴图：两个 pass，都编进同一对 d3d12_shadow_map / vulkan_shadow_map 目标。
#   Pass 1（阴影 pass，shaders/shadow_map_depth.hlsl，只有 VS）：场景从平行光视角
#  （正交 LookAt * Orthographic）渲染进一张 1024x1024、清成 1.0 的 D32_FLOAT 阴影贴图；
#   深度测试 LESS + 写入开，每个纹素保留离光源最近的深度。
#   Pass 2（主 pass，shaders/shadow_map.hlsl）：相机视角下看一个地面平面 + 旋转立方体 +
#   柱子 + 矮盒子；PS 把每个片元的光空间裁剪位置映射成阴影贴图 UV + 深度，减去常量 kShadowBias，
#   然后用 SampleCmpLevelZero 对 COMPARISON 采样器（LESS_EQUAL、POINT、CLAMP）做固定的 3x3 PCF：
#   每个 pass 4 次索引绘制（每帧 8 次）。
#   两个 pass 读同一块 192 字节的 b0 常量 {viewProj, lightViewProj, world}。
# Vulkan 源码位于 source/shadow_map/vulkan/*。和其他 demo 一样的占位模式：在那个目录有
# main.cpp 之前，生成的桩让 vulkan_shadow_map 可链接；
# 重新配置（build.bat）后一旦真实源文件存在就会换入。
set(SHADOW_MAP_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/shadow_map/vulkan/main.cpp)
    file(GLOB SHADOW_MAP_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/shadow_map/vulkan/*.cpp
        ${SOURCE_DIR}/shadow_map/vulkan/*.h)
else()
    set(SHADOW_MAP_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/shadow_map_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${SHADOW_MAP_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/shadow_map/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_shadow_map target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(SHADOW_MAP_VULKAN_SOURCES ${SHADOW_MAP_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(shadow_map
    SHADER_SET shadow_map
    HLSL ${SHADER_DIR}/shadow_map.hlsl
    EXTRA_SHADER_SET shadow_map_depth
    EXTRA_HLSL ${SHADER_DIR}/shadow_map_depth.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/shadow_map/d3d12/main.cpp
        ${SOURCE_DIR}/shadow_map/d3d12/ShadowMapResources.h
        ${SOURCE_DIR}/shadow_map/d3d12/ShadowMapDemo.h
    VULKAN_SOURCES
        ${SHADOW_MAP_VULKAN_SOURCES})

# GPU 计时：用硬件时间戳查询测量一帧 GPU 工作耗时。
# 没有新的 HLSL：渲染的画面就是 depth_test 的旋转立方体原样（REUSE_SHADER_SET depth_test，
# SHADER_DIR/depth_test.{vs,ps}.{cso,spv}），所以 --screenshot/--self-test 还是同一个场景。
# D3D12 侧：D3D12_QUERY_HEAP_TYPE_TIMESTAMP 堆（每帧 2 个查询：begin=0、end=1），在命令列表的
# 开头和结尾 EndQuery，把 ResolveQueryData 解析到 16 字节的 READBACK 缓冲，然后 Map() 之前先
# Context::WaitForGpu()；ms = (end - begin) * 1000 / queue->GetTimestampFrequency()。
# 每一渲染帧都向 stdout 打印一行固定格式："[TIMING] frame=<N> ms=<value>"（N 是从 0 开始的
# frameIndex）。结构化门禁按 --frames 数这些行而不是比较像素，所以这个 demo 不是像素对。
# 收尾摘要是 一条 [INFO] 日志。
# Vulkan 源码位于 source/gpu_timing/vulkan/*。和其他 demo 一样的占位模式：在那个目录有
# main.cpp 之前，生成的桩让 vulkan_gpu_timing 可链接；
# 重新配置（build.bat）后一旦真实源文件存在就会换入。
set(GPU_TIMING_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/gpu_timing/vulkan/main.cpp)
    file(GLOB GPU_TIMING_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/gpu_timing/vulkan/*.cpp
        ${SOURCE_DIR}/gpu_timing/vulkan/*.h)
else()
    set(GPU_TIMING_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/gpu_timing_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${GPU_TIMING_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/gpu_timing/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_gpu_timing target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(GPU_TIMING_VULKAN_SOURCES ${GPU_TIMING_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(gpu_timing
    REUSE_SHADER_SET depth_test
    D3D12_SOURCES
        ${SOURCE_DIR}/gpu_timing/d3d12/main.cpp
        ${SOURCE_DIR}/gpu_timing/d3d12/GpuTimingResources.h
        ${SOURCE_DIR}/gpu_timing/d3d12/GpuTimingDemo.h
    VULKAN_SOURCES
        ${GPU_TIMING_VULKAN_SOURCES})

# Deferred MRT：两个 pass，共同编成一个 d3d12_deferred_mrt / vulkan_deferred_mrt 目标对。
#   Pass 1（G-buffer，shaders/deferred_mrt_gbuffer.hlsl）：depth_test 的旋转立方体写两个
#   颜色附件 —— SV_Target0 R8G8B8A8_UNORM albedo 与 SV_Target1 R16G16B16A16_FLOAT 世界
#   法线（编码为 n*0.5+0.5）—— 外加 D32_FLOAT 深度。面法线在每个片元里由插值后的
#   立方体局部位置重建，并由 128 字节的 b0 {mvp, world} 块旋转。
#   Pass 2（光照，shaders/deferred_mrt_lighting.hlsl）：全屏 SV_VertexID 三角形采样
#   albedo（t0）、normal（t1）和 depth（t2，D32_FLOAT 纹理上的 R32_FLOAT SRV），用一个
#   POINT/CLAMP 采样器，并写出后备缓冲：左半边 N.L 光照，右半边线性化
#   深度可视化。显式 barrier：pass 2 之前两个颜色 RENDER_TARGET -> PIXEL_SHADER_RESOURCE，
#   深度 DEPTH_WRITE -> PIXEL_SHADER_RESOURCE，pass 2 之后反向迁回。
# Vulkan 源文件位于 source/deferred_mrt/vulkan/*。与其他示例相同的占位模式：
# 在该目录有 main.cpp 之前，生成的占位符保证 vulkan_deferred_mrt 可链接；
# 重新配置（build.bat）后一旦真实源文件存在就会换入。
set(DEFERRED_MRT_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/deferred_mrt/vulkan/main.cpp)
    file(GLOB DEFERRED_MRT_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/deferred_mrt/vulkan/*.cpp
        ${SOURCE_DIR}/deferred_mrt/vulkan/*.h)
else()
    set(DEFERRED_MRT_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/deferred_mrt_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${DEFERRED_MRT_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/deferred_mrt/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_deferred_mrt target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(DEFERRED_MRT_VULKAN_SOURCES ${DEFERRED_MRT_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(deferred_mrt
    SHADER_SET deferred_mrt_gbuffer
    HLSL ${SHADER_DIR}/deferred_mrt_gbuffer.hlsl
    EXTRA_SHADER_SET deferred_mrt_lighting
    EXTRA_HLSL ${SHADER_DIR}/deferred_mrt_lighting.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/deferred_mrt/d3d12/main.cpp
        ${SOURCE_DIR}/deferred_mrt/d3d12/DeferredMrtResources.h
        ${SOURCE_DIR}/deferred_mrt/d3d12/DeferredMrtDemo.h
    VULKAN_SOURCES
        ${DEFERRED_MRT_VULKAN_SOURCES})

# Resource states：一张离屏 R8G8B8A8_UNORM 纹理每帧走一遍显式状态循环，
# 用 ResourceBarrier + 固定的 [STATE] 日志（D3D12 + Vulkan 目标对）。
#   Pass 1（shaders/resource_states_scene.hlsl）：depth_test 旋转立方体 -> 离屏纹理
#   （RENDER_TARGET）+ D32_FLOAT 深度（DEPTH_WRITE）。
#   Pass 2（shaders/resource_states_display.hlsl）：全屏 SV_VertexID 三角形把 offscreen
#   作为 t0 SRV（POINT/CLAMP）采样，并把取反的颜色写到后备缓冲。
#   拷贝：RENDER_TARGET -> PIXEL_SHADER_RESOURCE -> COPY_SOURCE，CopyTextureRegion offscreen ->
#   copyTarget（copyTarget 全程保持 COPY_DEST）。
#   计算（shaders/resource_states_compute.hlsl，8x8 CSMain）：COPY_SOURCE -> UNORDERED_ACCESS，
#   u0 UAV 原地给 offscreen 上色：rgb = rgb * 0.8 + (0.10, 0.04, 0)，UAV barrier，然后
#   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE 再做一次最终 display pass，然后
#   PIXEL_SHADER_RESOURCE -> RENDER_TARGET 闭合循环。
#   日志：每帧 5 行「[STATE] offscreen: <from> -> <to>」（RENDER_TARGET ->
#   PIXEL_SHADER_RESOURCE -> COPY_SOURCE -> UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE ->
#   RENDER_TARGET），--frames 30 共 150 行。
# Vulkan 源文件位于 source/resource_states/vulkan/*。与其他示例相同的占位模式：
# 在该目录有 main.cpp 之前，生成的占位符保证
# vulkan_resource_states 可链接；重新配置（build.bat）后一旦真实源文件存在
# 就会换入。
set(RESOURCE_STATES_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/resource_states/vulkan/main.cpp)
    file(GLOB RESOURCE_STATES_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/resource_states/vulkan/*.cpp
        ${SOURCE_DIR}/resource_states/vulkan/*.h)
else()
    set(RESOURCE_STATES_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/resource_states_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${RESOURCE_STATES_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/resource_states/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_resource_states target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(RESOURCE_STATES_VULKAN_SOURCES ${RESOURCE_STATES_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(resource_states
    SHADER_SET resource_states_scene
    HLSL ${SHADER_DIR}/resource_states_scene.hlsl
    EXTRA_SHADER_SET resource_states_display
    EXTRA_HLSL ${SHADER_DIR}/resource_states_display.hlsl
    COMPUTE_SHADER_SET resource_states_compute
    COMPUTE_HLSL ${SHADER_DIR}/resource_states_compute.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/resource_states/d3d12/main.cpp
        ${SOURCE_DIR}/resource_states/d3d12/ResourceStatesResources.h
        ${SOURCE_DIR}/resource_states/d3d12/ResourceStatesDemo.h
    VULKAN_SOURCES
        ${RESOURCE_STATES_VULKAN_SOURCES})

# Cubemap skybox：程序生成的 64x64 RGBA8 cubemap（6 个面：+X,-X,+Y,-Y,+Z,-Z，由
# source/cubemap_skybox/CubemapSkyboxData.h 生成），在同一帧里被采样两次：
#   1. 天空盒 pass（shaders/cubemap_skybox_sky.hlsl）：全屏三角形，无顶点缓冲，深度关闭，
#      VS 由 SV_VertexID + 推送的基构造相机视线射线，PS 对 cubemap 采样；
#   2. 物体 pass（shaders/cubemap_skybox.hlsl）：depth_test 立方体旋转，带 POSITION+NORMAL
#      输入，深度 LESS + 写入，背面剔除；PS 用 reflect(-V, N) 对 cubemap 采样。
# 两个 pass 共用一个根签名 / pipeline layout、一个描述符集（SAMPLED_IMAGE cube
# 视图 + SAMPLER，LINEAR + CLAMP），以及 128 字节的 root-constant / push-constant 范围
# （天空盒推 64 字节，物体推 128 字节 = mvp + world）。
# D3D12：Texture2D DepthOrArraySize=6 + TEXTURECUBE SRV；Vulkan：CUBE_COMPATIBLE 图像 +
# VK_IMAGE_VIEW_TYPE_CUBE；两端都按自顶向下上传同样的 6 个面。
set(CUBEMAP_SKYBOX_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/cubemap_skybox/vulkan/main.cpp)
    file(GLOB CUBEMAP_SKYBOX_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/cubemap_skybox/vulkan/*.cpp
        ${SOURCE_DIR}/cubemap_skybox/vulkan/*.h)
else()
    set(CUBEMAP_SKYBOX_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/cubemap_skybox_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # 只生成到构建目录；从不提交，也不复制到 source/。
    file(WRITE ${CUBEMAP_SKYBOX_VULKAN_PLACEHOLDER}
        "// Generated placeholder from CMakeLists.txt: source/cubemap_skybox/vulkan/main.cpp is not present yet.\n"
        "// It only exists so the vulkan_cubemap_skybox target links while the Vulkan demo is in progress.\n"
        "int main() { return 0; }\n")
    set(CUBEMAP_SKYBOX_VULKAN_SOURCES ${CUBEMAP_SKYBOX_VULKAN_PLACEHOLDER})
endif()
add_graphics_demo(cubemap_skybox
    SHADER_SET cubemap_skybox
    HLSL ${SHADER_DIR}/cubemap_skybox.hlsl
    EXTRA_SHADER_SET cubemap_skybox_sky
    EXTRA_HLSL ${SHADER_DIR}/cubemap_skybox_sky.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/cubemap_skybox/CubemapSkyboxData.h
        ${SOURCE_DIR}/cubemap_skybox/d3d12/main.cpp
        ${SOURCE_DIR}/cubemap_skybox/d3d12/CubemapSkyboxResources.h
        ${SOURCE_DIR}/cubemap_skybox/d3d12/CubemapSkyboxDemo.h
    VULKAN_SOURCES
        ${SOURCE_DIR}/cubemap_skybox/CubemapSkyboxData.h
        ${CUBEMAP_SKYBOX_VULKAN_SOURCES})

# 先构建全部 HLSL 产物；每个 demo 可执行文件都依赖这个目标。
add_custom_target(shaders DEPENDS ${SHADER_OUTPUTS})
foreach(_demo_target IN LISTS GRAPHICS_DEMO_TARGETS)
    add_dependencies(${_demo_target} shaders)
endforeach()