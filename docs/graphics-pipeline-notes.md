# D3D12 / Vulkan minimal pipeline examples

Two executables that do the same thing: open a window, create a device, build a pipeline (PSO),
draw a triangle, and release everything cleanly on exit.
The code is deliberately written to be read side by side; the D3D12 and Vulkan field names map one to one.

## Directory layout

```
source/            all code that gets compiled lives here (CMake variable SOURCE_DIR)
  common/            platform-independent shared code (static library common)
    CommonConfig.h     window size, frames in flight, clear color — shared by both backends
    Window.h/.cpp      GLFW window: only opens a window, creates no graphics context; provides the HWND for D3D12
    Log.h/.cpp         tiny logger that also switches the console to UTF-8
    Check.h            HR() macro: throws when an HRESULT fails
    ShaderIO.h/.cpp    loads .cso / .spv binaries
    AppCommon.h/.cpp   command-line parsing + exit condition (--frames N frame limit)
  common/d3d12/      D3D12 foundation (static library d3d12_common)
    D3D12Context.h/.cpp  debug layer, factory, device, queue, swap chain, RTVs, frame slots, fence
  common/vulkan/     Vulkan foundation (static library vulkan_common)
    VkContext.h/.cpp     instance, validation layers, surface, device, swap chain, image views, render pass,
                         framebuffers, command pool/buffers, semaphores and fences
    VkCheck.h            VK_CHECK macro: throws when a VkResult fails (symmetric to HR())
  min_triangle/              minimal triangle (vertices computed in the shader, touches no resources)
    d3d12/main.cpp             D3D12 version: just root signature + PSO + record and draw
    vulkan/main.cpp            Vulkan version: just VkPipelineLayout + VkPipeline + record and draw
  resource_binding/          resource binding test (vertex buffer + per-frame constants + descriptors)
    d3d12/main.cpp             D3D12 version: only owns the PSO, command list, and main loop
    d3d12/ShaderBinding.h/.cpp D3D12 version: root signature, vertex/constant buffers, CBV descriptor heap, Bind()
    vulkan/main.cpp            Vulkan version: only owns the VkPipeline, command recording, main loop
    vulkan/ShaderBinding.h/.cpp Vulkan version: set layout, pipeline layout, vertex/UBO, descriptor set, Bind()
shaders/
  triangle.hlsl        shader for the minimal triangle, compiled twice by dxc (DXIL / SPIR-V)
  resource_binding.hlsl shader for the resource binding test (VSInput + b0 + b1)
```

The dividing line is "everything you need before you can draw anything": device, swap chain,
RTV/Framebuffer, and synchronization objects live in `common/<backend>/`; each demo only owns its own
PSO and the commands it records per frame. **There is no shared abstraction interface** (no virtual
base class like IRenderDevice): the two foundations are written separately because the differences
between the two APIs are exactly what we are here to learn — wrapping them in an interface would hide them.

## Building

The generator is **Ninja** (single-config), not MSBuild. Reason: `CMAKE_EXPORT_COMPILE_COMMANDS`
is only supported by the Makefile / Ninja generators, and with a single config each source file has
only one Debug entry in `compile_commands.json`, so the language server never mistakenly picks
Release compile options.

```powershell
.\build.bat                 # one shot: find VS, run vcvars64, configure + build (Debug)
.\build.bat release         # Release
.\build.bat clean           # wipe out/ and rebuild
```

Manual commands (from an x64 Developer Command Prompt):

```powershell
cmake --preset debug            # -> out/debug/
cmake --build --preset debug

cmake --preset release          # -> out/release/
cmake --build --preset release
```

Outputs (all under `out/`, keeping the repository root free of build directories):

```
out/debug/bin/d3d12_min_triangle.exe              # Debug
out/debug/bin/vulkan_min_triangle.exe
out/debug/bin/d3d12_resource_binding.exe
out/debug/bin/vulkan_resource_binding.exe
out/release/bin/...                              # same names for Release
```

`out/debug/compile_commands.json` is what clice / clangd consume. Because the build tree is not in
the `<project>/build/` location they look in by default, the Debug build also copies it to the
repository root (`compile_commands.json`), so the editor picks it up as soon as you open the project;
Release never overwrites the copy at the root.

The repository does not store `.sln` / `.vcxproj`: those are generated artifacts anyway and are
already excluded in `.gitignore`. To debug step by step, open the repository root in VS with
"Open Folder" (it reads `CMakePresets.json`). Do **not** hand-edit the generated project properties
— change `CMakeLists.txt` instead.

Running:

```powershell
.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe
.\out\debug\bin\d3d12_resource_binding.exe
.\out\debug\bin\vulkan_resource_binding.exe
.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # renders 120 frames then exits automatically, handy for scripted verification
```

Press ESC or close the window to exit.

## Key design points

**1. One HLSL source, two kinds of output**

CMake runs `dxc.exe` from the Vulkan SDK twice on `shaders/triangle.hlsl`:

| Target | Command | Output |
| --- | --- | --- |
| D3D12 | `dxc -T vs_6_0 -E VSMain ...` | `triangle.vs.cso` (DXIL) |
| Vulkan | `dxc -T vs_6_0 -E VSMain -spirv -fspv-entrypoint-name=main ...` | `triangle.vs.spv` (SPIR-V) |

`-fspv-entrypoint-name=main` is crucial: by default DXC writes the HLSL entry point name (`VSMain`)
into SPIR-V, while Vulkan passes `"main"` when creating the pipeline. Without renaming it to main,
you get an immediate "entry point not found" error.

**2. Vertices do not go into a buffer**

Both vertex shaders take only a single `SV_VertexID` parameter and look up vertex positions from a
table inside the shader. The benefit: D3D12's `InputLayout` is empty and Vulkan's
`VkPipelineVertexInputStateCreateInfo` is all zeros, skipping a whole chunk of boilerplate around
vertex buffers, upload heaps, and memory allocation, so attention stays on the device/pipeline.

**3. Y direction of the coordinate system**

HLSL clip space has Y pointing up, while Vulkan NDC has Y pointing down. The Vulkan version flips it
once with a negative-height viewport (`viewport.height = -h`, a Vulkan 1.1+ core feature), and the
two windows look exactly the same.

**4. Color space**

The Vulkan swap chain prefers `B8G8R8A8_UNORM` over `_SRGB`. An sRGB swap chain encodes the clear
color and shader output once more, turning the same 0.06 into ~0.25 on screen, which would not match
D3D12's UNORM. For proper color management, switch the format in `CreateSwapChain()` in
`source/common/vulkan/VkContext.cpp` to the `_SRGB` variant and change `kBackBufferFormat` in
`source/common/d3d12/D3D12Context.h` to match.

**5. Synchronization**

- D3D12: one `ID3D12CommandAllocator` per frame, a fence + Win32 event to wait for the GPU (inside `D3D12Context`).
- Vulkan: command buffers must be "one in flight per frame" (after submission they are pending and
  cannot be reset until the fence signals); `imageAvailable` semaphores are allocated per frame, while
  `renderFinished` must be allocated per **swap chain image** — presentation is asynchronous, and a
  semaphore cannot be reused before presentation is truly done with it. Allocating per frame triggers
  validation layer error `VUID-vkQueueSubmit-pSignalSemaphores-00067` (inside `VkContext`).

**6. Per-frame interface**

Both foundations expose the same pair of methods; the demo only records commands in between:

| Step | D3D12 | Vulkan |
| --- | --- | --- |
| Begin a frame | `BeginFrame()` → frame slot index (wait on fence + reset allocator) | `BeginFrame()` → `Frame{frameIndex, imageIndex, cmd}` (wait on fence + acquire image + reset command buffer) |
| End a frame | `EndFrame(slot, cmdList)` (execute + Present + record fence) | `EndFrame(frame)` (submit + present) |
| Before destruction | `WaitForGpu()` | `WaitIdle()` |

## Resource binding test (resource_binding)

The minimal triangle deliberately avoids "resources": vertices are computed in the shader and there
are no constants at all. This demo fills that gap and shows how the **resource entry points** of the
two APIs correspond to each other:

| Goal | D3D12 | Vulkan |
| --- | --- | --- |
| Declare resource entry points | root signature (`ID3D12RootSignature`) | pipeline layout (`VkPipelineLayout`) + descriptor set layout |
| Small per-frame data (offset/scale, 16 bytes) | root constants `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`, `SetGraphicsRoot32BitConstants(0, 4, ...)` | push constant, `vkCmdPushConstants(...)` |
| Regular constant buffer (tint) | descriptor table + one CBV in a descriptor heap, `SetGraphicsRootDescriptorTable(1, ...)` | descriptor set, `UNIFORM_BUFFER` at `binding = 1`, `vkCmdBindDescriptorSets(...)` |
| Vertex data | `IASetVertexBuffers` + `D3D12_INPUT_ELEMENT_DESC` in the PSO | `vkCmdBindVertexBuffers` + `VkVertexInputBinding/AttributeDescription` |
| Written by CPU, read by GPU | `D3D12_HEAP_TYPE_UPLOAD` + persistently mapped `Map` | `HOST_VISIBLE | HOST_COHERENT` + persistently mapped `vkMapMemory` |

A few easy-to-trip-on points, all commented in the code:

- `register(b1)` is mapped straight to SPIR-V `binding = 1` by dxc, so the Vulkan descriptor using
  binding 1 just lines up; no `-fvk-bind-register` needed.
- Push constants are a Vulkan-only concept; the shader branches on the build macro `SPIRV_PUSH_CONSTANTS`:
  the SPIR-V pass defines `-DSPIRV_PUSH_CONSTANTS=1` and marks the constant block as `[[vk::push_constant]]`;
  the DXIL pass does not.
- To use a descriptor table in D3D12, the root parameter type must be `DESCRIPTOR_TABLE` + `DESCRIPTOR_RANGE`
  (written as `TYPE_CBV` it can only be set with `SetGraphicsRootConstantBufferView`, no table possible);
  and the descriptor heap must carry `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE`, otherwise it cannot be read even when bound.
- For the Vulkan uniform buffer, call `vkGetBufferMemoryRequirements` and then `FindMemoryType` to pick
  the memory type; it cannot be specified out of thin air.
- The triangle would normally fill the window; here the `scale` constant (about 0.38, with a slight
  breathing motion) shrinks it to a small shape, and `offset` makes it drift slowly — **the picture
  moving means the constants really are read every frame**, while the vertex colors come from the
  vertex buffer. Those two points are what this demo wants to verify.

## Dependencies

Everything lives in the local `ThirdParty/`; configuring needs no network.

| Library | Purpose | Form |
| --- | --- | --- |
| GLFW 3.5.1 | Window + Win32 message loop + `glfwCreateWindowSurface` | Official prebuilt binaries: `glfw3.dll` + `glfw3dll.lib` + headers |
| volk 1.4.363 | Vulkan function pointer loader | Sources `volk.c`/`volk.h`, built into a static library |
| DirectXMath | Math (not used by these examples yet) | Ships with the Windows SDK |

Why GLFW is used as a DLL rather than a static library: the official binaries come in only one CRT
flavor (`/MD`), and linking the static library from a Debug configuration (`/MDd`) reports `LNK4098`
(MSVCRT conflict). With the DLL, the two CRTs stay independent and both builds are clean. In CMake,
`copy_glfw_dll()` copies the DLL next to the executables after every build.

The D3D12 side links only the system libraries `d3d12.lib` / `dxgi.lib` and uses no helpers such as
`d3dx12.h`; every struct field is written out so it is clear which fields are mandatory.

## Known observations

- **AMD + validation layers**: `vkCreateSwapchainKHR` occasionally reports
  `pCreateInfo->flags has VkSwapchainCreateFlagBitsKHR values (MUTABLE_FORMAT)`.
  The `flags` actually passed in are 0; it is a false positive and does not affect execution.
- **Window fixed at 1280x720**: to avoid Vulkan swap chain recreation (dozens of lines of boilerplate),
  resizing is disabled for now. Adding resize support requires handling `VK_ERROR_OUT_OF_DATE_KHR` and
  recreating the swapchain / imageView / framebuffer / renderPass association.