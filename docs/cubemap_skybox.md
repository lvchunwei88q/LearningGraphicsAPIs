# `cubemap_skybox` — a procedural cube map sampled as a skybox and as a reflection on the rotating cube

What you will see: a 6-face procedural cube map fills the screen as a cubemap skybox (green on the left, cyan on the right, blue at the bottom, yellow at the top), and the rotating cube in the middle reflects that same cube map through `reflect(-V, N)` — its top face shows the yellow sky, its front faces show the blue ground. The scene is identical on both backends.
Targets: `d3d12_cubemap_skybox`, `vulkan_cubemap_skybox` — HLSL: `shaders/cubemap_skybox.hlsl` (object pass) + `shaders/cubemap_skybox_sky.hlsl` (sky pass) — Sources: `source/cubemap_skybox/d3d12/`, `source/cubemap_skybox/vulkan/`, shared scene data `source/cubemap_skybox/CubemapSkyboxData.h`.

## What it shows

- **A cube map as a texture type, not six 2D textures.** One resource holds 6 faces (`+X, -X, +Y, -Y, +Z, -Z`), sampled with a 3D direction vector instead of UV coordinates. D3D12 uses a `Texture2D` with `DepthOrArraySize = 6` and a `D3D12_SRV_DIMENSION_TEXTURECUBE` SRV; Vulkan uses a 2D image with `arrayLayers = 6`, `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`, and a `VK_IMAGE_VIEW_TYPE_CUBE` view.
- **Two viewers in one frame.** Pass 1 is a fullscreen `SV_VertexID` triangle (no vertex buffer, depth test/write OFF) whose pixel shader samples the cube map with the camera view ray of each pixel. Pass 2 is the `depth_test` rotating cube with `POSITION + NORMAL` vertices, depth LESS + write and back-face culling; its pixel shader computes `R = reflect(-V, N)` and samples the same cube map.
- **CLAMP_TO_EDGE + LINEAR** on both APIs: cube map faces must clamp at their borders instead of wrapping, and linear filtering blends texels inside each face.
- **One shared procedural cube map.** `source/cubemap_skybox/CubemapSkyboxData.h` generates the 6 x 64x64 RGBA8 faces on the CPU (per-face base colour + u/v gradients + 8-texel checkerboard + 16-texel grid lines), plus the 24 cube vertices (position + normal), 36 indices and camera constants, so both backends upload bit-identical texels and use identical transforms.

The point of this demo is that a cube map is one resource with six layers, sampled by direction, and that D3D12 and Vulkan sample it to the same pixels when the layer order, row order and sampler state match.

## How to run

```powershell
.\out\debug\bin\d3d12_cubemap_skybox.exe --frames 120
.\out\debug\bin\vulkan_cubemap_skybox.exe --frames 120
.\out\debug\bin\d3d12_cubemap_skybox.exe --frames 30 --freeze-time 0.723 --screenshot d3d12.ppm --self-test
.\out\debug\bin\vulkan_cubemap_skybox.exe --frames 30 --freeze-time 0.723 --screenshot vulkan.ppm --self-test
```

- Expected on screen: the procedural cube map covers the whole background (green `-X` on the left, cyan `-Z` on the right, blue `-Y` at the bottom, yellow `+Y` at the top edge); the cube spins at `RotateY(t * 0.8) * RotateX(t * 0.48)` around the origin, seen from `(2.6, 2.0, 3.4)` with `Perspective(0.9 rad, aspect, 0.1, 100)`. Its faces show reflected cube-map colours: yellow on the upward-facing face, blue on the camera-facing sides at the frozen time.
- Controls: `ESC` or close the window to exit; `--frames N` exits automatically after N frames (`0` = run until closed).
- Exit code `0` on success; a failure prints `[ERROR] ...` to stdout and returns `1`.
- Requirements: none beyond the repository README.

## Key D3D12 steps

Source: `source/cubemap_skybox/d3d12/CubemapSkyboxResources.h`, `CubemapSkyboxDemo.h`.

1. **Root signature** — one root parameter `b0` with 32 DWORDs (128 bytes, VERTEX) for root constants, one root parameter with a descriptor table of 1 SRV (`t0`, PIXEL), and a static sampler `s0` (`D3D12_FILTER_MIN_MAG_MIP_LINEAR`, `AddressU/V/W = D3D12_TEXTURE_ADDRESS_MODE_CLAMP`, PIXEL).
2. **Cube map resources** — `CreateCommittedResource` on `D3D12_HEAP_TYPE_DEFAULT`: `Dimension = TEXTURE2D`, `Width = Height = 64`, `DepthOrArraySize = 6`, `MipLevels = 1`, `Format = DXGI_FORMAT_R8G8B8A8_UNORM`, initial state `COPY_DEST`. `GetCopyableFootprints(desc, 0, 6, 0, footprints, numRows, rowSizeInBytes, &totalBytes)` — note `numRows` and `rowSizeInBytes` are arrays of 6 elements for 6 subresources. Copy each face's 64 rows into the UPLOAD staging buffer at `footprints[face].Offset` with stride `footprints[face].Footprint.RowPitch`, then record 6 `CopyTextureRegion` calls (`D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT` staging -> `D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX` with `SubresourceIndex = face`), transition `COPY_DEST -> PIXEL_SHADER_RESOURCE` with one `ResourceBarrier`, `Close`, `ExecuteCommandLists`, `WaitForGpu`.
3. **Cube SRV** — `D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV`, `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE`, 1 descriptor; `D3D12_SHADER_RESOURCE_VIEW_DESC` with `ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE`, `Format = R8G8B8A8_UNORM`, `TextureCube.MostDetailedMip = 0`, `MipLevels = 1`, `ResourceMinLODClamp = 0`.
4. **Two PSOs sharing the root signature** — sky PSO: `InputLayout = {nullptr, 0}`, `CullMode = D3D12_CULL_MODE_NONE`, `DepthEnable = FALSE`, `DepthWriteMask = ZERO`; object PSO: `POSITION` (`R32G32B32_FLOAT`, offset 0) + `NORMAL` (`R32G32B32_FLOAT`, offset 12), `CullMode = D3D12_CULL_MODE_BACK`, `FrontCounterClockwise = TRUE`, `DepthEnable = TRUE`, `DepthWriteMask = ALL`, `DepthFunc = D3D12_COMPARISON_FUNC_LESS`. Both use `DSVFormat = D32_FLOAT`, `RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM`.
5. **Per-frame recording** — `BeginFrame` -> back buffer barrier `PRESENT -> RENDER_TARGET` -> `OMSetRenderTargets` + clear color and depth 1.0 -> `SetGraphicsRootSignature`, `SetDescriptorHeaps` + `SetGraphicsRootDescriptorTable(1, ...)` -> sky PSO, `SetGraphicsRoot32BitConstants(0, 16, &skyData, 0)` (camera basis `right/up/forward/pad`, 64 bytes), `DrawInstanced(3, 1, 0, 0)` -> object PSO, `SetGraphicsRoot32BitConstants(0, 32, &transform, 0)` (`mvp` + `world`, 128 bytes), `IASetVertexBuffers` / `IASetIndexBuffer`, `DrawIndexedInstanced(36, 1, 0, 0, 0)` -> barrier `RENDER_TARGET -> PRESENT` -> `Close` -> `EndFrame`.
6. **Cleanup** — command list, both PSOs, root signature, SRV heap and cube map, upload-heap vertex/index buffers, depth buffer + DSV heap, shader byte arrays.

## Key Vulkan steps

Source: `source/cubemap_skybox/vulkan/CubemapSkyboxDemo.h`.

1. **Render pass and targets** — the same two-attachment pass as `texture_sampling` (color swap chain format `LOAD CLEAR` / `STORE` / `finalLayout = PRESENT_SRC_KHR`; depth `VK_FORMAT_D32_SFLOAT` cleared to 1.0), per-swap-chain-image color views, D32 depth image/view and framebuffers `{colorView, depthView}`.
2. **Cube map image + upload** — `vkCreateImage`: `flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`, `imageType = VK_IMAGE_TYPE_2D`, `format = VK_FORMAT_R8G8B8A8_UNORM`, `extent = {64, 64, 1}`, `mipLevels = 1`, `arrayLayers = 6`, `usage = TRANSFER_DST | SAMPLED`, `tiling = OPTIMAL`; allocate `DEVICE_LOCAL` memory. On a one-shot command buffer: barrier `UNDEFINED -> TRANSFER_DST_OPTIMAL` covering all 6 layers, one `vkCmdCopyBufferToImage` with 6 `VkBufferImageCopy` regions (`bufferOffset = face * 64*64*4`, `baseArrayLayer = face`, `layerCount = 1`, `imageExtent = {64, 64, 1}`), barrier `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` covering all 6 layers; submit, `vkQueueWaitIdle`, destroy staging buffer and transient pool. `vkCreateImageView` with `viewType = VK_IMAGE_VIEW_TYPE_CUBE`, `baseArrayLayer = 0`, `layerCount = 6`, `aspectMask = COLOR`.
3. **Sampler** — `VK_FILTER_LINEAR` min/mag, `VK_SAMPLER_MIPMAP_MODE_LINEAR`, `addressModeU/V/W = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE`, `anisotropyEnable = VK_FALSE`, `compareEnable = VK_FALSE`, `minLod = 0`, `maxLod = VK_LOD_CLAMP_NONE`.
4. **Descriptor set 0** — binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` (cube view, `imageLayout = SHADER_READ_ONLY_OPTIMAL`), binding 1 `VK_DESCRIPTOR_TYPE_SAMPLER`, both `VK_SHADER_STAGE_FRAGMENT_BIT`, written once with `vkUpdateDescriptorSets`.
5. **Pipeline layout + two graphics pipelines** — one layout: set 0 + one `VkPushConstantRange` (`VK_SHADER_STAGE_VERTEX_BIT`, offset 0, size 128 bytes). Sky pipeline: no vertex input, `cullMode = NONE`, `depthTestEnable = FALSE`, `depthWriteEnable = FALSE`, shaders `cubemap_skybox_sky.vs/ps.spv`. Object pipeline: binding 0 stride 24 with locations 0 (`POSITION`, `R32G32B32_SFLOAT` @ 0) and 1 (`NORMAL`, `R32G32B32_SFLOAT` @ 12), `cullMode = BACK`, `frontFace = COUNTER_CLOCKWISE`, `depthTestEnable = TRUE`, `depthWriteEnable = TRUE`, `depthCompareOp = LESS`, shaders `cubemap_skybox.vs/ps.spv`. Both use negative-height viewport and the same render pass.
6. **Per-frame recording** — `BeginFrame`, begin command buffer/render pass with color + depth clear values, bind descriptor set 0 once, bind sky pipeline, `vkCmdPushConstants(VERTEX, 0, 64, &sky)`, `vkCmdDraw(3, 1, 0, 0)`, bind object pipeline, `vkCmdPushConstants(VERTEX, 0, 128, &transform)`, bind vertex/index buffers, `vkCmdDrawIndexed(36, 1, 0, 0, 0)`, end render pass/command buffer, `EndFrame`.
7. **Cleanup order** — both pipelines, pipeline layout, descriptor pool, descriptor set layout, sampler, cube view/image/memory, vertex/index buffers and memories, framebuffers, depth view/image/memory, color views, render pass.

## D3D12 ↔ Vulkan mapping table

| Step | D3D12 | Vulkan |
| --- | --- | --- |
| Cube map resource | `D3D12_RESOURCE_DESC{Texture2D, DepthOrArraySize = 6, R8G8B8A8_UNORM, COPY_DEST}` | `VkImageCreateInfo{flags = CUBE_COMPATIBLE_BIT, arrayLayers = 6, R8G8B8A8_UNORM, TRANSFER_DST \| SAMPLED}` |
| Cube map upload | 6 `CopyTextureRegion` (`SubresourceIndex = 0..5`) from UPLOAD staging + `GetCopyableFootprints` | 1 `vkCmdCopyBufferToImage` with 6 `VkBufferImageCopy` regions (`baseArrayLayer = 0..5`) |
| Cube map layout | `ResourceBarrier COPY_DEST -> PIXEL_SHADER_RESOURCE` | `VkImageMemoryBarrier UNDEFINED -> TRANSFER_DST_OPTIMAL`, then `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` (6 layers) |
| Cube map view | SRV `D3D12_SRV_DIMENSION_TEXTURECUBE` (`TextureCube.MostDetailedMip/MipLevels`) | `VkImageView{viewType = VK_IMAGE_VIEW_TYPE_CUBE, layerCount = 6}` |
| Sampler | static sampler `s0` in root signature: `MIN_MAG_MIP_LINEAR` + `CLAMP` on U/V/W | `VkSampler`: `VK_FILTER_LINEAR` + `VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE` on U/V/W |
| Texture binding | descriptor table `t0` in shader-visible CBV_SRV_UAV heap | descriptor set 0 binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` |
| Frame constants | root constants `b0`: 16 DWORDs (sky) / 32 DWORDs (object) | push constants `VERTEX` offset 0: 64 bytes (sky) / 128 bytes (object) |
| Sky pipeline | `InputLayout = {nullptr, 0}`, `CullMode = NONE`, `DepthEnable = FALSE` | `vertexBindingDescriptionCount = 0`, `cullMode = VK_CULL_MODE_NONE`, `depthTestEnable = FALSE` |
| Object pipeline | `POSITION` + `NORMAL` input layout, `CullMode = BACK`, `FrontCounterClockwise = TRUE`, `DepthFunc = LESS` | binding 0 stride 24, locations 0/1 `R32G32B32_SFLOAT`, `cullMode = BACK`, `frontFace = COUNTER_CLOCKWISE`, `depthCompareOp = LESS` |
| Sky draw | `SetPipelineState(skyPso)` + `DrawInstanced(3, 1, 0, 0)` | `vkCmdBindPipeline(skyPipeline)` + `vkCmdDraw(3, 1, 0, 0)` |
| Object draw | `SetPipelineState(objectPso)` + `IASetVertexBuffers` / `IASetIndexBuffer` + `DrawIndexedInstanced(36, ...)` | `vkCmdBindPipeline(objectPipeline)` + `vkCmdBindVertexBuffers` / `vkCmdBindIndexBuffer` + `vkCmdDrawIndexed(36, ...)` |
| Shared scene data | `source/cubemap_skybox/CubemapSkyboxData.h` (`GenerateSkyboxFaces`, `kCubeVertices`, `kCubeIndices`, camera constants) | same header |

Face order contract (identical on both APIs): layer 0 = `+X`, 1 = `-X`, 2 = `+Y`, 3 = `-Y`, 4 = `+Z`, 5 = `-Z`; each face is 64 rows uploaded top row first. Both backends use the same order and the same camera/reflection math (`source/cubemap_skybox/CubemapSkyboxData.h`), and the cross-backend screenshot check below confirms the sampled orientation matches.

## Things that bite

- **`GetCopyableFootprints` writes per-subresource arrays, not scalars.** With 6 subresources, passing `&numRows` / `&rowSizeInBytes` where the function expects arrays of 6 `UINT` / `UINT64` overflows the stack and corrupts the surrounding frame. Measured symptom in this demo: `d3d12_cubemap_skybox.exe` printed `[Cubemap] ... upload ... SRV ready`, then hung silently with no further log (the corrupted frame hung while destroying locals / returning to `Init`, before PSO creation). Fix: `UINT numRows[kFaceCount]{}` and `UINT64 rowSizeInBytes[kFaceCount]{}`; single-subresource demos like `texture_sampling` never see it with scalar pointers.
- **Vulkan cube views require `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` at image creation.** Creating the `VK_IMAGE_VIEW_TYPE_CUBE` view over an image without this flag is invalid; the validation layer reports it and the view cannot be used. Also set `arrayLayers = 6` on the image and `layerCount = 6` on both the view and the layout-transition barriers.
- **Do not let the sky pass write depth.** The sky fullscreen triangle is emitted at `z = 1.0`; if depth test/write were enabled, it would either be rejected or fill the depth buffer with 1.0. The sky PSO/pipeline disables depth test and write; the object pass then draws the cube with the normal `LESS` depth test over the cleared `1.0` depth buffer.
- **128-byte push constant budget.** The object pass pushes `mvp` + `world` = 128 bytes, exactly the Vulkan minimum guaranteed range, so the camera position in the shader is a compile-time constant (`float3(2.6, 2.0, 3.4)`, the same `kCameraEye` as the CPU) instead of another push constant. The sky pass pushes only 64 bytes (`SkyData` padded to 4 float4s) into the same 128-byte range. D3D12 reserves 32 DWORDs for `b0` and passes 16 DWORDs for the sky, 32 for the object.
- **Face order and row direction are a cross-API contract.** Both backends upload layer 0..5 = `+X, -X, +Y, -Y, +Z, -Z` with row 0 = top row, and keep the negative-height Vulkan viewport; no flip or layer permutation is applied on either side. Reordering layers or flipping rows on only one backend would change the sky and the reflection immediately. With the contract above, the measured cross-backend diff is 4 pixels at ±1 LSB (`maxDelta 1`, 0 pixels beyond tolerance 8), so no known cross-API boundary remains for this demo.
- **Vulkan swap-chain validation warning is a known whitelist entry.** `vkCreateSwapchainKHR(): ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR ...` appears once per Vulkan run; it is the shared whitelisted false positive in `scripts/known-warnings.txt`, not a bug in this demo.

## Verification

| Check | D3D12 | Vulkan |
| --- | --- | --- |
| Build (`build.bat debug`, after rebasing on master) | PASS | PASS — real sources (`source/cubemap_skybox/vulkan/main.cpp`), no placeholder |
| `--frames 120` exit code | 0 | 0 |
| `[ERROR]` lines in stdout | 0 | 0 |
| `[WARN]` / validation lines | 0 | 1 — whitelisted `vkCreateSwapchainKHR` `VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR` warning |
| Startup log | `[Cubemap] 6 x 64x64 RGBA8 faces uploaded (98304-byte staging, 6 CopyTextureRegion, COPY_DEST -> PIXEL_SHADER_RESOURCE, TEXTURECUBE SRV ready)`; `PSO created (cubemap skybox: ...)` | `[Cubemap] 6 x 64x64 RGBA8 faces uploaded (98304-byte staging, 6 copy regions, TRANSFER_DST -> SHADER_READ_ONLY_OPTIMAL, CUBE view ready)`; `VkPipeline created x2 (cubemap skybox: ...)` |
| Last log lines | `Rendered 120 frames in total`, `D3D12 resources released` | `Rendered 120 frames in total`, `Vulkan resources released` |
| `--frames 30 --freeze-time 0.723 --screenshot ... --self-test` | exit 0; `[self-test] PASS: 829616 pixels differ from the clear color`; 1280x720 PPM, 2,764,816 bytes, SHA-256 `E3A282718A9681DA1A4AD3657AAFF4ED78BD3A096283249CD40837C6A2B61CFD` | exit 0; `[self-test] PASS: 829616 pixels differ from the clear color`; 1280x720 PPM, 2,764,816 bytes, SHA-256 `44F37AB9FB84B68C591BCD0213E87AAAF98F1DEAB410A8B4E84A54D29EBB4AB4` |
| Cross-backend pixel comparison (`scripts/compare-ppm.ps1`) | reference | **PASS** — 921,600 pixels, differing pixels (any delta) = 4 (0.00%), pixels beyond tolerance 8 = 0 (0.000%), max channel delta = 1; the 4 differing pixels are `(430,208)`, `(689,484)`, `(611,532)`, `(571,545)`, each ±1 on one channel inside the cube silhouette |
| Gate subset (`pwsh scripts/verify.ps1 -SkipBuild -BuildTag debug -OnlyDemos cubemap_skybox`) | `d3d12_cubemap_skybox` PASS (exit 0, 0 errors, 0 bad warnings) | `vulkan_cubemap_skybox` PASS (exit 0, 0 errors, 0 bad warnings); pair table `cubemap_skybox 0.000% maxDelta 1 PASS`; subset summary: `2 target(s) 2 PASS, 1 pair(s) 1 PASS, 0 functional check(s) 0 PASS` (filtered run, not the whole-repository baseline) |

Result: PASS — both backends produce the same frame at `--freeze-time 0.723`: 829,616 non-clear pixels each, 0.000% beyond tolerance 8, max channel delta 1 on 4 pixels of ±1 LSB inside the cube silhouette (accepted; target was maxDelta ≤ 1). Whole-repository gate baseline: see [verification.md](verification.md).
Tooling: `scripts/verify.ps1` runs the whole table; the baseline for all demos lives in [verification.md](verification.md).