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

add_shader_set(triangle ${SHADER_DIR}/triangle.hlsl)
add_shader_set(resource_binding ${SHADER_DIR}/resource_binding.hlsl)

add_custom_target(shaders DEPENDS ${SHADER_OUTPUTS})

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
# 5. Minimal triangle: device and swap chain live in the two libraries above, so only the PSO and draw remain here.
#    Directory layout matches the resource binding pair: source/min_triangle/{d3d12,vulkan}.
#    Executable names remain d3d12_min_triangle / vulkan_min_triangle.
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
# 6. Resource binding test: two source files per backend.
#    main.cpp         only owns the PSO / pipeline / main loop
#    ShaderBinding.*  only owns how the resources the shaders need are created and bound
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