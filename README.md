# LearningGraphicsAPIs

A minimal, runnable side-by-side study of **Direct3D 12** and **Vulkan**: one shader, one picture.
Each backend builds its device and pipeline (PSO) from scratch to draw a single triangle; a separate
`resource_binding` pair shows how "resources" such as vertex buffers, per-frame constants, and
descriptors are bound to the pipeline.

## Contents

| Directory | Description |
| --- | --- |
| `source/common/` | Platform-independent shared code (GLFW window, logging, HRESULT assertions, shader loading, command-line parsing, `DemoRunner.h` main loop, `CommonMath.h`/`Vertex.h`, `--screenshot`/`--self-test`/`--freeze-time`) + shared constants |
| `source/common/d3d12/` | D3D12 foundation: debug layer, device, command queue, swap chain, RTVs, frame slots and synchronization |
| `source/common/vulkan/` | Vulkan foundation: instance, validation layers, surface, device, swap chain, render pass, command buffers, synchronization |
| `source/min_triangle/` | Minimal triangle test: `TriangleDemo.h` + a thin `main.cpp` each under `d3d12/` and `vulkan/` (root signature/pipeline layout -> PSO -> draw; the shared loop is in `common/DemoRunner.h`) |
| `source/resource_binding/` | Resource binding test: vertex buffer + per-frame constants + descriptor table/descriptor set; `ResourceBindingDemo.h` owns the pipeline, `main.cpp` is a thin entry point, `ShaderBinding.*` owns the resources |
| `source/depth_test/` | Depth test test: rotating 3D cube with a D32_FLOAT depth buffer, back-face culling and MVP constants (D3D12 implemented; Vulkan counterpart pending its source files) |
| `source/texture_sampling/` | Texture sampling test: rotating textured cube with a procedural 64x64 RGBA8 texture, staging upload, SRV and a LINEAR+WRAP sampler (D3D12 implemented; Vulkan counterpart pending its source files) |
| `source/instancing/` | Instancing test: 5x5x5 grid of 125 cubes in ONE `DrawIndexedInstanced(36, 125)` call; per-instance float4x4 model + color in an 80-byte-step instance buffer bound as input slot 1, with one shared RotateY matrix per frame (D3D12 implemented; Vulkan counterpart pending its source files) |
| `source/render_to_texture/` | Render-to-texture test: pass 1 draws the cube into an offscreen RGBA8_UNORM texture with its own D32_FLOAT depth, pass 2 presents it with a `SV_VertexID` fullscreen triangle sampling the offscreen SRV (RENDER_TARGET -> PIXEL_SHADER_RESOURCE -> RENDER_TARGET barriers; D3D12 implemented; Vulkan counterpart pending its source files) |
| `source/compute_shader/` | Compute shader test: `compute_plasma.hlsl` (`[numthreads(8,8,1)]`, Dispatch 160x90x1) fills an RGBA8_UNORM UAV texture with animated plasma + coordinate rulers, then the unmodified `render_to_texture_present.hlsl` samples it as an SRV (UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS barriers; D3D12 implemented; Vulkan counterpart pending its source files) |
| `source/blending_msaa/` | Blending + MSAA test: opaque rotating cube (blend OFF, depth write ALL) then 5 semi-transparent view-aligned quads drawn far->near (SRC_ALPHA/INV_SRC_ALPHA + ADD, depth write ZERO, shared `blending_msaa.hlsl`), all rendered into 4x MSAA RGBA8_UNORM + D32_FLOAT targets and resolved to the single-sampled back buffer (ResolveSubresource with explicit barriers; D3D12 implemented; Vulkan counterpart pending its source files) |
| `shaders/triangle.hlsl` | HLSL for the minimal triangle; built with `dxc` into DXIL (D3D12) and SPIR-V (Vulkan) |
| `shaders/resource_binding.hlsl` | HLSL for the resource binding test (vertex input + b0 constants + b1 constant buffer) |
| `ThirdParty/` | Local third-party libraries (prebuilt GLFW binaries + volk sources), each with its own LICENSE |
| `VERSION` | Version number computed by `vcalc` from git history, read at CMake configure time |
| `docs/` | Design notes, how the two APIs map to each other, and pitfalls encountered |

For more details see [docs/graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md);
for third-party components and licenses see [ThirdPartyNotices.md](ThirdPartyNotices.md).

## Requirements

- Windows 10/11 x64
- Visual Studio 2026 (with MSVC v145 and the Windows SDK)
- Vulkan SDK 1.4.x with the `VULKAN_SDK` environment variable set (the build uses its `dxc.exe`)
- CMake 3.25+
- Ninja (ships with the VS installation; `build.bat` locates it automatically)
- A GPU driver supporting D3D12 and Vulkan 1.1+

The third-party libraries (GLFW, volk) are already in `ThirdParty/`, so configuring and building
**never needs network access**:

| Component | Form | Path |
| --- | --- | --- |
| GLFW 3.5.1 | Official prebuilt binaries (`glfw3.dll` + `glfw3dll.lib` + headers) | `ThirdParty/GLFW/` |
| volk 1.4.363 | Sources (`volk.c` / `volk.h`), built as a static library of this project | `ThirdParty/volk/` |

`glfw3.dll` is copied next to the executables after every build, so you can double-click them to run.

## Building

The easiest way is `build.bat` in the repository root (locates VS, calls vcvars64, builds Debug by default):

```powershell
.\build.bat              # Debug
.\build.bat release      # Release
.\build.bat clean        # delete out/ and rebuild from scratch (Debug by default)
.\build.bat clean release
```

Equivalent manual commands (run from an **x64 Developer Command Prompt**, or use `build.bat`):

```powershell
cmake --preset debug           # configure Debug; output goes to out/debug/
cmake --build --preset debug

cmake --preset release         # configure Release; output goes to out/release/
cmake --build --preset release
```

The generator is **Ninja** (not MSBuild). That is how `compile_commands.json` can be exported,
and each source file has only one Debug entry, so the language server never picks up Release
compile options. Debug and Release are two separate directories and never overwrite each other's
cache. All build output stays under `out/`, keeping the repository root clean.

Outputs:

```
out/debug/bin/d3d12_min_triangle.exe           # Debug
out/debug/bin/vulkan_min_triangle.exe
out/debug/bin/d3d12_resource_binding.exe
out/debug/bin/vulkan_resource_binding.exe
out/release/bin/...                            # same names for Release
```

## Running

```powershell
.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe

.\out\debug\bin\d3d12_resource_binding.exe            # resource binding test: D3D12
.\out\debug\bin\vulkan_resource_binding.exe           # resource binding test: Vulkan

.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # exits automatically after 120 frames, handy for scripted verification
```

Press ESC or close the window to exit.

## Version number

The version is not written by hand; `vcalc` derives it from git history: the oldest commit is
`0.0.0.0`, and every later commit bumps one digit according to its own change type
(`breaking` / `api` / `fix` / `chore`). The answers live in `.git/vcalc/`; only the `VERSION`
file is committed.

```powershell
vcalc list        # show the version computed for every commit (asks for each change type the first time)
vcalc write       # write the latest version into ./VERSION
```

`CMakeLists.txt` reads `VERSION` and passes it to `project()`, printing `-- Project version: x.y.z.w`
at configure time.

## Language server (clice / clangd)

`CMAKE_EXPORT_COMPILE_COMMANDS=ON` produces `out/debug/compile_commands.json`. Because the build
tree is not in the `build/` location clangd looks in by default, the Debug build also **copies one
copy to the repository root**, so the editor finds it as soon as you open the project, with no
path configuration needed:

```
E:\git_project\LearningGraphicsAPIs\compile_commands.json
```

You can also point at the original in the build directory:
`E:\git_project\LearningGraphicsAPIs\out\debug\compile_commands.json`.
Release builds never overwrite the copy at the root (it is only produced by Debug), so `_DEBUG`
blocks do not turn gray in the editor.

To step through the code in VS, open the repository root with "Open Folder" (VS reads
`CMakePresets.json`); no `.sln` is needed.

## Notes

- The repository **does not keep any VS project files** (`.sln` / `.vcxproj` are generated
  artifacts and are already excluded in `.gitignore`). To change the configuration, edit
  `CMakeLists.txt`.
- GLFW is used as a DLL: `glfw3.dll` must sit next to the executable (CMake copies it automatically).
  The official binaries come in only one CRT flavor (`/MD`); linking the static library from a
  Debug configuration triggers `LNK4098`, hence the DLL.
- The window is fixed at 1280x720 and not resizable; swap chain recreation is not implemented yet.
- `compile_commands.json` is produced by the Ninja / Makefile generators; the Visual Studio
  generator does **not** support it, so do not reconfigure with `-G "Visual Studio ..."` or it will
  stop being updated.
- `out/` and the `compile_commands.json` at the root are build artifacts, already excluded in
  `.gitignore`; do not commit them.

## License

MIT, see [LICENSE.txt](LICENSE.txt).