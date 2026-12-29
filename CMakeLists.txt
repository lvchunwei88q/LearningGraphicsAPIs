cmake_minimum_required(VERSION 3.25)

# The version number is computed by vcalc from git history and written to VERSION at the repo root (vcalc write).
# Read it here and pass it to project(); it is also exposed as a macro to all targets so the program can print it.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" PROJECT_VERSION_STRING LIMIT_COUNT 1)
string(STRIP "${PROJECT_VERSION_STRING}" PROJECT_VERSION_STRING)

project(LearningGraphicsAPIs VERSION ${PROJECT_VERSION_STRING} LANGUAGES C CXX)

message(STATUS "Project version: ${PROJECT_VERSION}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Export compile_commands.json for language servers such as clice / clangd.
# Note: only the Makefile / Ninja generators support this; the Visual Studio generator ignores it.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The build tree lives under out/debug and out/release, not in the <project>/build/ location
# language servers look in by default, so the Debug build also copies a copy to the repo root
# (the root is an ancestor of the source files, so clangd finds it by itself).
if(CMAKE_EXPORT_COMPILE_COMMANDS AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_custom_target(copy_compile_commands ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_BINARY_DIR}/compile_commands.json"
                "${CMAKE_SOURCE_DIR}/compile_commands.json"
        COMMENT "Copy compile_commands.json to the repository root (for clice/clangd)"
        VERBATIM)
endif()

# The sources are UTF-8 (including comments); without telling MSVC, the GBK code page garbles them or errors out.
if (MSVC)
    add_compile_options(/utf-8)
endif()

# Executables go to build/bin; the two demos share the same common static library.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# ---------------------------------------------------------------------------
# 1. Locate the Vulkan SDK (relies on the VULKAN_SDK environment variable)
# ---------------------------------------------------------------------------
find_package(Vulkan REQUIRED)
message(STATUS "Vulkan headers: ${Vulkan_INCLUDE_DIR}")

# ---------------------------------------------------------------------------
# 2. Third-party libraries: all kept local in ThirdParty/, no network at configure time.
#    GLFW uses the official prebuilt binaries (lib-vc2026); volk is just volk.c/volk.h.
# ---------------------------------------------------------------------------
set(THIRD_PARTY_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty)

# GLFW: official prebuilt binaries. The DLL flavor is used here (glfw3dll.lib import + glfw3.dll),
# because the official libraries come in only one CRT flavor (/MD), and linking the static library
# from a Debug configuration (/MDd) reports LNK4098. With the DLL, the two CRTs stay independent
# and there is no mixed-CRT link error.
add_library(glfw SHARED IMPORTED)
set_target_properties(glfw PROPERTIES
    IMPORTED_IMPLIB                "${THIRD_PARTY_DIR}/GLFW/lib/glfw3dll.lib"
    IMPORTED_LOCATION              "${THIRD_PARTY_DIR}/GLFW/bin/glfw3.dll"
    INTERFACE_INCLUDE_DIRECTORIES  "${THIRD_PARTY_DIR}/GLFW/include")

# Copy the DLL next to the executable so users do not have to copy it by hand.
function(copy_glfw_dll target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${THIRD_PARTY_DIR}/GLFW/bin/glfw3.dll"
                "$<TARGET_FILE_DIR:${target}>"
        COMMENT "Copy glfw3.dll")
endfunction()

# volk: a single .c file, compiled directly as a static library of this project.
add_library(volk STATIC "${THIRD_PARTY_DIR}/volk/volk.c")
target_include_directories(volk PUBLIC "${THIRD_PARTY_DIR}/volk" ${Vulkan_INCLUDE_DIR})
# VK_NO_PROTOTYPES: do not link vulkan-1.lib; all entry points are fetched from vulkan-1.dll at runtime by volk.
target_compile_definitions(volk PUBLIC VK_NO_PROTOTYPES)

# ---------------------------------------------------------------------------
# 3. Shader compilation: one HLSL source, dxc produces DXIL (.cso) and SPIR-V (.spv).
#    To add a new shader, call add_shader_set(<name>) to register all 4 outputs at once.
# ---------------------------------------------------------------------------
set(SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shaders)
set(SHADER_OUT_DIR ${CMAKE_BINARY_DIR}/shaders)

find_program(DXC_EXECUTABLE NAMES dxc dxc.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if (NOT DXC_EXECUTABLE)
    message(FATAL_ERROR "dxc.exe not found: make sure the VULKAN_SDK environment variable is set (this project uses the dxc from the Vulkan SDK)")
endif()
message(STATUS "dxc: ${DXC_EXECUTABLE}")

# When SPIRV=TRUE add -spirv; -fspv-entrypoint-name=main renames the entry point to "main" as Vulkan requires;
# -DSPIRV_PUSH_CONSTANTS expands the constant block into [[vk::push_constant]] (the DXIL compiler does not accept that attribute).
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

# One HLSL source -> 4 outputs (vs/ps x DXIL/SPIR-V), accumulated into SHADER_OUTPUTS.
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

# Compute shader set: one HLSL source -> cs.cso + cs.spv (entry CSMain, profile cs_6_0).
# The existing add_shader_set only knows the VSMain/PSMain graphics pair, so compute-only
# demos need this small sibling; register it through add_graphics_demo(... COMPUTE_SHADER_SET ...
# COMPUTE_HLSL ...) below. It appends to SHADER_OUTPUTS exactly like add_shader_set.
function(add_compute_shader_set NAME HLSL)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.cs.cso ${HLSL} cs_6_0 CSMain FALSE)
    add_dxc_shader(${SHADER_OUT_DIR}/${NAME}.cs.spv ${HLSL} cs_6_0 CSMain TRUE)
    set(SHADER_OUTPUTS ${SHADER_OUTPUTS}
        ${SHADER_OUT_DIR}/${NAME}.cs.cso ${SHADER_OUT_DIR}/${NAME}.cs.spv
        PARENT_SCOPE)
endfunction()

# Shader sets are registered below together with their demo pair (add_graphics_demo), which keeps
# one demo's HLSL source and its two executables in a single place.

# ---------------------------------------------------------------------------
# 4. Shared code (all under source/), split into three parts:
#    common        platform-independent window/log/assertions/shader IO/command line + shared constants
#    d3d12_common  D3D12 foundation: device, command queue, swap chain, RTVs, frame slots/sync
#    vulkan_common Vulkan foundation: instance, device, swap chain, render pass, command buffers, sync
#    The split keeps each demo on its own set of headers (otherwise d3d12_demo would also be forced to include Vulkan headers).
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
# 5. Demo pairs: every demo has the same shape —
#      source/<demo>/d3d12/   + source/<demo>/vulkan/   + shaders/<shader>.hlsl
#    and builds into two executables, d3d12_<demo> and vulkan_<demo>.
#    add_graphics_demo() registers the shader set and both targets in one call, so adding a new
#    example only means writing its sources and adding one call at the bottom of this file.
#    (The actual demo -> shader mapping can differ from the directory name, e.g. min_triangle uses
#    the `triangle` shader set; both target names stay d3d12_<demo> / vulkan_<demo>.)
#    A demo with two rendering passes can register a second shader set with
#    EXTRA_SHADER_SET + EXTRA_HLSL (e.g. render_to_texture: scene pass + present pass); both sets
#    are compiled and added to SHADER_OUTPUTS just like the primary one.
#    A compute-only demo (no VS/PS of its own) uses COMPUTE_SHADER_SET + COMPUTE_HLSL instead of
#    SHADER_SET + HLSL; add_shader_set / add_compute_shader_set are called for whichever pair(s)
#    are present. (compute_shader uses COMPUTE_SHADER_SET with the shared render_to_texture_present
#    VS/PS compiled earlier, so it registers only its .cs set here.)
#    A demo that REUSES another demo's shader outputs unchanged (e.g. resize_swapchain_rebuild loads
#    depth_test.{vs,ps}.cso) declares REUSE_SHADER_SET <name> and no SHADER_SET/HLSL: nothing new
#    is compiled, the shared `shaders` target already builds those outputs for the owning demo.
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

    # Compile each HLSL source into <SHADER_SET>.{vs,ps}.{cso,spv} (or <NAME>.cs.{cso,spv} for
    # compute); add_shader_set / add_compute_shader_set append to SHADER_OUTPUTS, so forward the
    # accumulated list to our parent scope (the top-level list).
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

    # The `shaders` target is created after all demo calls (its DEPENDS list needs every shader output);
    # remember the targets so the dependency can be attached there.
    set(GRAPHICS_DEMO_TARGETS ${GRAPHICS_DEMO_TARGETS} d3d12_${DEMO} vulkan_${DEMO} PARENT_SCOPE)
endfunction()

# Minimal triangle: root signature/pipeline layout + PSO + draw a triangle.
add_graphics_demo(min_triangle
    SHADER_SET triangle
    HLSL ${SHADER_DIR}/triangle.hlsl
    D3D12_SOURCES
        ${SOURCE_DIR}/min_triangle/d3d12/main.cpp
        ${SOURCE_DIR}/min_triangle/d3d12/TriangleDemo.h
    VULKAN_SOURCES
        ${SOURCE_DIR}/min_triangle/vulkan/main.cpp
        ${SOURCE_DIR}/min_triangle/vulkan/TriangleDemo.h)

# Resource binding test: vertex buffer + per-frame constants + descriptor table/descriptor set.
# ShaderBinding.* owns the resources, ResourceBindingDemo.h owns the pipeline and per-frame recording.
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

# Depth test: rotating 3D cube with a D32_FLOAT depth buffer, back-face culling and MVP constants.
# The shared HLSL is shaders/depth_test.hlsl; the Vulkan sources live in source/depth_test/vulkan/*
# (Vulkan side). Until they exist, a generated placeholder main keeps the vulkan_depth_test target
# buildable; once source/depth_test/vulkan/main.cpp is present, a re-configure (build.bat) swaps in
# the real sources automatically, so this file does not need to be edited when the Vulkan demo lands.
set(DEPTH_TEST_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/depth_test/vulkan/main.cpp)
    file(GLOB DEPTH_TEST_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/depth_test/vulkan/*.cpp
        ${SOURCE_DIR}/depth_test/vulkan/*.h)
else()
    set(DEPTH_TEST_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/depth_test_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Texture sampling: rotating cube with a procedural 64x64 RGBA8 texture, staging upload, SRV and
# a LINEAR+WRAP sampler. Shared HLSL is shaders/texture_sampling.hlsl; the Vulkan sources live in
# source/texture_sampling/vulkan/*. Same placeholder pattern as depth_test: until that directory has
# its main.cpp, a generated stub keeps vulkan_texture_sampling linkable; a re-configure (build.bat)
# swaps in the real sources once they exist, without editing this file.
set(TEXTURE_SAMPLING_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/texture_sampling/vulkan/main.cpp)
    file(GLOB TEXTURE_SAMPLING_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/texture_sampling/vulkan/*.cpp
        ${SOURCE_DIR}/texture_sampling/vulkan/*.h)
else()
    set(TEXTURE_SAMPLING_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/texture_sampling_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Instancing: one DrawIndexedInstanced(36, 125) call draws a 5x5x5 grid of cubes; per-instance
# float4x4 model + color live in an 80-byte instance buffer bound as input slot 1 (step rate 1),
# while a single RotateY matrix spins the whole field from 128 bytes of b0 constants.
# Shared HLSL is shaders/instancing.hlsl; the Vulkan sources live in source/instancing/vulkan/*.
# Same placeholder pattern as depth_test/texture_sampling: until that directory has its main.cpp,
# a generated stub keeps vulkan_instancing linkable; a re-configure (build.bat) swaps in the real
# sources once they exist, without editing this file.
set(INSTANCING_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/instancing/vulkan/main.cpp)
    file(GLOB INSTANCING_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/instancing/vulkan/*.cpp
        ${SOURCE_DIR}/instancing/vulkan/*.h)
else()
    set(INSTANCING_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/instancing_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Render to texture: two passes per frame. Pass 1 draws the rotating cube (same vertices and mvp
# as depth_test) into an offscreen RGBA8_UNORM texture with its own D32_FLOAT depth; pass 2 draws
# a fullscreen triangle from SV_VertexID that samples the offscreen texture and writes it to the
# back buffer. Two shader sets (scene + present) because the passes have different entry points,
# input layouts and resource bindings:
#   shaders/render_to_texture_scene.hlsl   (VSMain/PSMain: pos+color + mvp -> offscreen bands)
#   shaders/render_to_texture_present.hlsl (VSMain/PSMain: SV_VertexID fullscreen triangle + sampler)
# The Vulkan sources live in source/render_to_texture/vulkan/*. Same placeholder pattern as the
# other demos: until that directory has its main.cpp, a generated stub keeps vulkan_render_to_texture
# linkable; a re-configure (build.bat) swaps in the real sources once they exist.
set(RENDER_TO_TEXTURE_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/render_to_texture/vulkan/main.cpp)
    file(GLOB RENDER_TO_TEXTURE_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/render_to_texture/vulkan/*.cpp
        ${SOURCE_DIR}/render_to_texture/vulkan/*.h)
else()
    set(RENDER_TO_TEXTURE_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/render_to_texture_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Compute shader: compute_plasma.hlsl fills an RGBA8_UNORM 1280x720 UAV texture (b0 16B constants
# time/width/height + u0 storage image; 8x8 threads/group -> 160x90 dispatch), then the SAME
# present pass from render_to_texture (shaders/render_to_texture_present.hlsl + POINT/CLAMP
# sampler) draws it to the back buffer: 1 Dispatch + 1 DrawInstanced(3,1) per frame, no geometry.
# compute_plasma is a compute-only shader set (cs_6_0 -> out/debug/shaders/compute_plasma.cs.{cso,spv});
# the present VS/PS are the already-registered render_to_texture_present set — the `shaders` target
# below builds all outputs for every demo, so compute_shader reuses them verbatim without a copy.
# The Vulkan sources live in source/compute_shader/vulkan/*. Same placeholder pattern as the other
# demos: until that directory has its main.cpp, a generated stub keeps vulkan_compute_shader
# linkable; a re-configure (build.bat) swaps in the real sources once they exist.
set(COMPUTE_SHADER_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/compute_shader/vulkan/main.cpp)
    file(GLOB COMPUTE_SHADER_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/compute_shader/vulkan/*.cpp
        ${SOURCE_DIR}/compute_shader/vulkan/*.h)
else()
    set(COMPUTE_SHADER_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/compute_shader_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Blending + MSAA: one shared shader pair (shaders/blending_msaa.hlsl, VertexPCA POSITION+COLOR float4)
# drives two PSOs: an opaque cube (blend OFF, depth LESS + write ALL, cull BACK) drawn first, then
# 5 semi-transparent quads (blend SRC_ALPHA/INV_SRC_ALPHA + ADD, depth LESS + write ZERO, cull NONE)
# drawn far->near. Everything renders into 4x MSAA RGBA8_UNORM color + D32_FLOAT depth targets and is
# resolved to the single-sampled back buffer with ResolveSubresource + explicit transition barriers.
# The Vulkan sources live in source/blending_msaa/vulkan/*. Same placeholder pattern as the other
# demos: until that directory has its main.cpp, a generated stub keeps vulkan_blending_msaa linkable;
# a re-configure (build.bat) swaps in the real sources once they exist.
set(BLENDING_MSAA_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/blending_msaa/vulkan/main.cpp)
    file(GLOB BLENDING_MSAA_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/blending_msaa/vulkan/*.cpp
        ${SOURCE_DIR}/blending_msaa/vulkan/*.h)
else()
    set(BLENDING_MSAA_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/blending_msaa_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Resize + swap chain rebuild: rotating depth_test cube rendered into a resizable window. On resize
# (WM_EXITSIZEMOVE or the scripted --resize-test) Context::Resize waits for the GPU, releases the
# RTV heap/back buffers, calls ResizeBuffers, re-fetches the back buffers/recreates RTVs; the demo
# rebuilds its D32_FLOAT depth buffer + DSV and uses the new size for viewport/scissor/projection.
# The PSO and shaders are size-independent: it REUSES the existing depth_test shader outputs
# (SHADER_DIR/depth_test.{vs,ps}.cso) unchanged, so no new shader set is compiled (REUSE_SHADER_SET).
# The Vulkan sources live in source/resize_swapchain_rebuild/vulkan/*. Same placeholder pattern as
# the other demos: until that directory has its main.cpp, a generated stub keeps
# vulkan_resize_swapchain_rebuild linkable; a re-configure (build.bat) swaps in the real sources.
set(RESIZE_SWAPCHAIN_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/resize_swapchain_rebuild/vulkan/main.cpp)
    file(GLOB RESIZE_SWAPCHAIN_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/resize_swapchain_rebuild/vulkan/*.cpp
        ${SOURCE_DIR}/resize_swapchain_rebuild/vulkan/*.h)
else()
    set(RESIZE_SWAPCHAIN_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/resize_swapchain_rebuild_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Compute buffer readback: deterministic 1024 x float4 input in an UPLOAD StructuredBuffer; a
# compute pass (shaders/compute_readback.hlsl, [numthreads(64,1,1)], each thread 8 elements ->
# Dispatch(2,1,1), out = in * 2.0 + float4(1,2,3,4)) writes a DEFAULT-heap RWStructuredBuffer;
# a UAV barrier + CopyBufferRegion copies it into a READBACK-heap buffer; a fence is waited on
# before Map()/Unmap(); the CPU compares all 1024 elements against common::ComputeReadbackExpected()
# with tolerance 0. --expect-failure makes the shader drop +1 on the last element's X so the
# validation must catch the mismatch and exit non-zero (negative control). Presentation is a tiny
# fullscreen-triangle PSO (shaders/compute_readback_present.hlsl) drawing the validated output
# buffer as 32x32 colour blocks, so --screenshot/--self-test have real pixels.
# The Vulkan sources live in source/compute_buffer_readback/vulkan/*. Same placeholder pattern as
# the other demos: until that directory has its main.cpp, a generated stub keeps
# vulkan_compute_buffer_readback linkable; a re-configure (build.bat) swaps in the real sources.
set(COMPUTE_BUFFER_READBACK_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/compute_buffer_readback/vulkan/main.cpp)
    file(GLOB COMPUTE_BUFFER_READBACK_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/compute_buffer_readback/vulkan/*.cpp
        ${SOURCE_DIR}/compute_buffer_readback/vulkan/*.h)
else()
    set(COMPUTE_BUFFER_READBACK_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/compute_buffer_readback_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Shadow map: two passes, both compiling to one d3d12_shadow_map / vulkan_shadow_map target pair.
#   Pass 1 (shadow pass, shaders/shadow_map_depth.hlsl, VS only): the scene is rendered from a
#   directional light (orthographic LookAt * Orthographic) into a 1024x1024 D32_FLOAT shadow map
#   cleared to 1.0; depth test LESS + write ON keeps the nearest-to-light depth per texel.
#   Pass 2 (main pass, shaders/shadow_map.hlsl): camera view of a ground plane + rotating cube +
#   pillar + low box; the PS maps each fragment's light clip position to shadow-map UV + depth,
#   subtracts a constant kShadowBias, and does a fixed 3x3 PCF with SampleCmpLevelZero against a
#   COMPARISON sampler (LESS_EQUAL, POINT, CLAMP): 4 indexed draws in each pass (8 per frame).
#   Both passes read the same 192-byte b0 constants block {viewProj, lightViewProj, world}.
# The Vulkan sources live in source/shadow_map/vulkan/*. Same placeholder pattern as the other
# demos: until that directory has its main.cpp, a generated stub keeps vulkan_shadow_map linkable;
# a re-configure (build.bat) swaps in the real sources once they exist.
set(SHADOW_MAP_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/shadow_map/vulkan/main.cpp)
    file(GLOB SHADOW_MAP_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/shadow_map/vulkan/*.cpp
        ${SOURCE_DIR}/shadow_map/vulkan/*.h)
else()
    set(SHADOW_MAP_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/shadow_map_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# GPU timing: measures how long one frame of GPU work takes with hardware timestamp queries.
# No new HLSL: the rendered frame is depth_test's rotating cube unchanged (REUSE_SHADER_SET depth_test,
# SHADER_DIR/depth_test.{vs,ps}.{cso,spv}), so --screenshot/--self-test stay on the same scene.
# D3D12 side: D3D12_QUERY_HEAP_TYPE_TIMESTAMP heap (2 queries per frame: begin=0, end=1), EndQuery at
# the top and the bottom of the command list, ResolveQueryData into a 16-byte READBACK buffer, then
# Context::WaitForGpu() before Map(); ms = (end - begin) * 1000 / queue->GetTimestampFrequency().
# Every rendered frame prints one fixed-format line on stdout: "[TIMING] frame=<N> ms=<value>" (N is
# the 0-based frameIndex). The structural gate check counts these lines against --frames instead of
# comparing pixels, so this demo is NOT a pixel pair. The closing summary is an [INFO] line.
# The Vulkan sources live in source/gpu_timing/vulkan/*. Same placeholder pattern as the other
# demos: until that directory has its main.cpp, a generated stub keeps vulkan_gpu_timing linkable;
# a re-configure (build.bat) swaps in the real sources once they exist.
set(GPU_TIMING_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/gpu_timing/vulkan/main.cpp)
    file(GLOB GPU_TIMING_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/gpu_timing/vulkan/*.cpp
        ${SOURCE_DIR}/gpu_timing/vulkan/*.h)
else()
    set(GPU_TIMING_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/gpu_timing_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Deferred MRT: two passes, both compiling to one d3d12_deferred_mrt / vulkan_deferred_mrt target pair.
#   Pass 1 (G-buffer, shaders/deferred_mrt_gbuffer.hlsl): the depth_test rotating cube writes two
#   color attachments — SV_Target0 R8G8B8A8_UNORM albedo and SV_Target1 R16G16B16A16_FLOAT world
#   normal encoded as n*0.5+0.5 — plus D32_FLOAT depth. The face normal is rebuilt per fragment
#   from the interpolated cube-local position and rotated by the 128-byte b0 {mvp, world} block.
#   Pass 2 (lighting, shaders/deferred_mrt_lighting.hlsl): a fullscreen SV_VertexID triangle samples
#   albedo (t0), normal (t1) and depth (t2, R32_FLOAT SRV over the D32_FLOAT texture) with one
#   POINT/CLAMP sampler and writes the back buffer: left half N.L lighting, right half linearized
#   depth visualization. Explicit barriers: both colors RENDER_TARGET -> PIXEL_SHADER_RESOURCE and
#   depth DEPTH_WRITE -> PIXEL_SHADER_RESOURCE before pass 2, and the reverse after it.
# The Vulkan sources live in source/deferred_mrt/vulkan/*. Same placeholder pattern as the other
# demos: until that directory has its main.cpp, a generated stub keeps vulkan_deferred_mrt linkable;
# a re-configure (build.bat) swaps in the real sources once they exist.
set(DEFERRED_MRT_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/deferred_mrt/vulkan/main.cpp)
    file(GLOB DEFERRED_MRT_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/deferred_mrt/vulkan/*.cpp
        ${SOURCE_DIR}/deferred_mrt/vulkan/*.h)
else()
    set(DEFERRED_MRT_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/deferred_mrt_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Resource states: one offscreen R8G8B8A8_UNORM texture walks an explicit state cycle every
# frame with ResourceBarrier + fixed [STATE] logs (D3D12 + Vulkan target pair).
#   Pass 1 (shaders/resource_states_scene.hlsl): depth_test rotating cube -> offscreen texture
#   (RENDER_TARGET) + D32_FLOAT depth (DEPTH_WRITE).
#   Pass 2 (shaders/resource_states_display.hlsl): fullscreen SV_VertexID triangle samples offscreen
#   as t0 SRV (POINT/CLAMP) and writes inverted colors to the back buffer.
#   Copy: RENDER_TARGET -> PIXEL_SHADER_RESOURCE -> COPY_SOURCE, CopyTextureRegion offscreen ->
#   copyTarget (copyTarget stays COPY_DEST all run).
#   Compute (shaders/resource_states_compute.hlsl, 8x8 CSMain): COPY_SOURCE -> UNORDERED_ACCESS,
#   u0 UAV tints offscreen in place: rgb = rgb * 0.8 + (0.10, 0.04, 0), UAV barrier, then
#   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE and a final display pass, then
#   PIXEL_SHADER_RESOURCE -> RENDER_TARGET to close the cycle.
#   Log: 5 lines per frame "[STATE] offscreen: <from> -> <to>" (RENDER_TARGET ->
#   PIXEL_SHADER_RESOURCE -> COPY_SOURCE -> UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE ->
#   RENDER_TARGET), 150 lines over --frames 30.
# The Vulkan sources live in source/resource_states/vulkan/*. Same placeholder pattern as the
# other demos: until that directory has its main.cpp, a generated stub keeps
# vulkan_resource_states linkable; a re-configure (build.bat) swaps in the real sources once
# they exist.
set(RESOURCE_STATES_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/resource_states/vulkan/main.cpp)
    file(GLOB RESOURCE_STATES_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/resource_states/vulkan/*.cpp
        ${SOURCE_DIR}/resource_states/vulkan/*.h)
else()
    set(RESOURCE_STATES_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/resource_states_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Cubemap skybox: a procedural 64x64 RGBA8 cube map (6 faces: +X,-X,+Y,-Y,+Z,-Z, generated in
# source/cubemap_skybox/CubemapSkyboxData.h) sampled twice in the same frame:
#   1. sky pass (shaders/cubemap_skybox_sky.hlsl): fullscreen triangle, no vertex buffer, depth OFF,
#      VS builds the camera view ray from SV_VertexID + pushed basis, PS samples the cubemap;
#   2. object pass (shaders/cubemap_skybox.hlsl): the depth_test cube spinning with POSITION+NORMAL
#      input, depth LESS + write, back-face culling; PS samples the cubemap with reflect(-V, N).
# Both passes share one root signature / pipeline layout, one descriptor set (SAMPLED_IMAGE cube
# view + SAMPLER, LINEAR + CLAMP), and a 128-byte root-constant / push-constant range
# (sky pushes 64 bytes, object pushes 128 bytes = mvp + world).
# D3D12: Texture2D DepthOrArraySize=6 + TEXTURECUBE SRV; Vulkan: CUBE_COMPATIBLE image +
# VK_IMAGE_VIEW_TYPE_CUBE; both upload the same 6 faces top-first.
set(CUBEMAP_SKYBOX_VULKAN_SOURCES "")
if (EXISTS ${SOURCE_DIR}/cubemap_skybox/vulkan/main.cpp)
    file(GLOB CUBEMAP_SKYBOX_VULKAN_SOURCES CONFIGURE_DEPENDS
        ${SOURCE_DIR}/cubemap_skybox/vulkan/*.cpp
        ${SOURCE_DIR}/cubemap_skybox/vulkan/*.h)
else()
    set(CUBEMAP_SKYBOX_VULKAN_PLACEHOLDER ${CMAKE_BINARY_DIR}/generated/cubemap_skybox_vulkan_placeholder.cpp)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    # Generated into the build tree only; never committed and never copied to source/.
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

# Build all HLSL outputs first; every demo executable depends on this target.
add_custom_target(shaders DEPENDS ${SHADER_OUTPUTS})
foreach(_demo_target IN LISTS GRAPHICS_DEMO_TARGETS)
    add_dependencies(${_demo_target} shaders)
endforeach()