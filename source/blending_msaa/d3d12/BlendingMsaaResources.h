// ---------------------------------------------------------------------------
// [Blending + MSAA] D3D12 resources — creation and one-time setup
//
// This example teaches two things that are easy to get wrong and often asked about:
//   1. alpha blending  — transparent surfaces blended over the opaque scene in back-to-front order
//   2. 4x MSAA         — render into a multisampled color + depth target, then resolve to the
//                        single-sampled back buffer before Present
//
// Scene (fixed camera, same as depth_test: LookAt({2.6, 2.0, 3.4}) -> origin, FOV 0.9, aspect 16/9):
//   * OPAQUE      : the depth_test cube, scaled to 0.9 and rotating around Y + X, alpha = 1.0,
//                   back-face culling, depth test LESS + depth write ON, blending OFF.
//   * TRANSPARENT : 5 semi-transparent quads (RGBA, alpha 0.45) placed perpendicular to the view
//                   direction ("billboards") at increasing view depths, each rotated in the view
//                   plane so its edges are diagonal (antialiasing is visible on them). They are
//                   stored and drawn far -> near:
//                     Q0 depth 5.2 (BEHIND the cube: the cube occludes its center via depth test)
//                     Q1 3.0, Q2 2.6, Q3 2.2, Q4 1.8 (all in front of the cube, over each other)
//                   They share the transparent PSO: blending SRC_ALPHA / INV_SRC_ALPHA, depth test
//                   LESS, depth WRITE OFF, culling OFF.
//
// Why MSAA is rendered offscreen and resolved (the choice made here):
//   A DXGI/D3D12 flip-model swap chain only supports single-sampled back buffers, so the back
//   buffer cannot be created with SampleDesc {4, 0} and the 4x target must be a separate
//   multisampled texture. D3D12 also has no implicit resolve on Present: after the draws the
//   multisampled color target is transitioned to RESOLVE_SOURCE, the single-sampled back buffer to
//   RESOLVE_DEST, ResolveSubresource averages the 4 samples of every pixel in one copy, and both
//   resources are transitioned back. The alternative (left out here to keep it simple) would be
//   resolving into a separate single-sampled texture and then copying/blitting it to the back
//   buffer; resolving straight into the back buffer costs one fewer full-screen pass and is valid
//   because both resources are R8G8B8A8_UNORM with the same size.
//
// Resource states across one frame:
//   MSAA color : RENDER_TARGET  (clear + opaque + transparent draws)
//                  -(barrier)-> RESOLVE_SOURCE -> ResolveSubresource -> RESOLVE_SOURCE
//                  -(barrier)-> RENDER_TARGET   (ready for next frame)
//   MSAA depth : DEPTH_WRITE    (clear + depth test/write; never used as anything else -> no barrier)
//   back buffer: PRESENT        -(barrier)-> RESOLVE_DEST -> ResolveSubresource -> RESOLVE_DEST
//                  -(barrier)-> PRESENT         (ready for EndFrame -> Present)
//
// D3D12 <-> Vulkan mapping (the Vulkan twin lives in source/blending_msaa/vulkan/):
//   MSAA color texture  SampleDesc{4,0}, RTV view TEXTURE2DMS   <-> VkImage samples=4, VkImageView 2D + color attachment
//   MSAA depth texture  SampleDesc{4,0}, DSV view TEXTURE2DMS   <-> VkImage samples=4, D32_FLOAT depth attachment
//   PSO SampleDesc {4,0} + MultisampleEnable TRUE               <-> VkPipelineMultisampleStateCreateInfo rasterizationSamples=4
//   BlendState SRC_ALPHA / INV_SRC_ALPHA, ADD, write RGBA       <-> VkPipelineColorBlendAttachmentState (same factors, mask RGBA)
//   DepthStencilState opaque: write ALL / LESS                  <-> opaque depth test LESS, write enable
//   DepthStencilState transparent: write ZERO / LESS            <-> transparent depth test LESS, write disabled
//   ResolveSubresource(backBuffer, msaaColor, RGBA8_UNORM) + barriers <-> vkCmdResolveImage (msaa -> swapchain image,
//                                                                    color attachment -> resolve attachment / transfer barriers)
//   No alpha-to-coverage (BlendState.AlphaToCoverageEnable=FALSE)<-> alphaToCoverageEnable=VK_FALSE, alphaToOneEnable=VK_FALSE
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

// --- Camera shared by the vertex setup here and the per-frame matrices in BlendingMsaaDemo.h ---
// Same position/target/up/fov as depth_test; the cube is just scaled down (0.9) in its vertices.
inline common::float3 CameraEye() { return {2.6f, 2.0f, 3.4f}; }
inline common::float3 CameraTarget() { return {0.0f, 0.0f, 0.0f}; }
inline common::float3 CameraUp() { return {0.0f, 1.0f, 0.0f}; }
inline common::float4x4 CameraView() {
    return common::LookAt(CameraEye(), CameraTarget(), CameraUp());
}
inline common::float4x4 CameraProjection(float aspect) {
    return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
}

class BlendingMsaaResources {
public:
    // 4x MSAA, matching the PSO SampleDesc {4, 0} and the Vulkan rasterizationSamples = 4.
    static constexpr UINT kSampleCount = 4;
    // MSAA color format == back-buffer format (RGBA8_UNORM), so ResolveSubresource needs no format
    // conversion and the existing DemoRunner capture path (which reads the back buffer) works.
    static constexpr DXGI_FORMAT kMsaaColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
    static constexpr UINT kCubeIndexCount = 36;   // 6 faces * 2 triangles * 3 indices
    static constexpr UINT kQuadVertexCount = 30;  // 5 quads * 6 vertices (no index buffer)

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateMsaaTargetsAndViews();
        CreateBuffers();
        CreatePipelineStates();
        CreateCommandList();
    }

    // Resets the demo command list for this frame slot (a reset command list forgets PSO/root/IA
    // bindings, so BlendingMsaaDemo.h binds everything again after this call).
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_transparentPipelineState.Reset();
        m_opaquePipelineState.Reset();
        m_rootSignature.Reset();
        m_dsvHeap.Reset();
        m_rtvHeap.Reset();
        m_msaaDepth.Reset();
        m_msaaColor.Reset();
        m_quadVertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_cubeVertexBuffer.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_context = nullptr;
    }

    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* OpaquePipelineState() const { return m_opaquePipelineState.Get(); }
    ID3D12PipelineState* TransparentPipelineState() const { return m_transparentPipelineState.Get(); }

    ID3D12Resource* MsaaColor() const { return m_msaaColor.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE MsaaRtvHandle() const {
        return m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE MsaaDsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }

    const D3D12_VERTEX_BUFFER_VIEW& CubeVertexBufferView() const { return m_cubeVertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& CubeIndexBufferView() const { return m_indexBufferView; }
    const D3D12_VERTEX_BUFFER_VIEW& QuadVertexBufferView() const { return m_quadVertexBufferView; }

private:
    // =======================================================================
    // Geometry
    // =======================================================================
    // Opaque cube: the exact depth_test cube (same corners, same colors, same 36 CCW indices),
    // only scaled to half-extent 0.9 so the transparent quads around it stay inside the view.
    // Every vertex uses VertexPCA with alpha = 1.0 (blending is OFF for this PSO anyway).
    static constexpr common::VertexPCA kCubeVertices[8] = {
        {{-0.9f, -0.9f, -0.9f}, {0.25f, 0.25f, 0.25f, 1.0f}}, // 0: back-bottom-left
        {{ 0.9f, -0.9f, -0.9f}, {1.00f, 0.25f, 0.25f, 1.0f}}, // 1: back-bottom-right
        {{ 0.9f,  0.9f, -0.9f}, {1.00f, 1.00f, 0.25f, 1.0f}}, // 2: back-top-right
        {{-0.9f,  0.9f, -0.9f}, {0.25f, 1.00f, 0.25f, 1.0f}}, // 3: back-top-left
        {{-0.9f, -0.9f,  0.9f}, {0.25f, 0.25f, 1.00f, 1.0f}}, // 4: front-bottom-left
        {{ 0.9f, -0.9f,  0.9f}, {1.00f, 0.25f, 1.00f, 1.0f}}, // 5: front-bottom-right
        {{ 0.9f,  0.9f,  0.9f}, {1.00f, 1.00f, 1.00f, 1.0f}}, // 6: front-top-right
        {{-0.9f,  0.9f,  0.9f}, {0.25f, 1.00f, 1.00f, 1.0f}}, // 7: front-top-left
    };

    // Same 36 uint16 indices as depth_test: CCW when seen from outside; FrontCounterClockwise = TRUE.
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // One transparent quad, described in VIEW space:
    //   depth     : distance from the eye along the view direction (smaller = nearer)
    //   offsetX/Y : center offset in the image plane (right / up), in view-space units
    //   halfW/H   : half width/height in view-space units (so the on-screen size scales with 1/depth)
    //   rotation  : rotation inside the image plane (radians) -> diagonal edges show MSAA
    //   color     : straight RGBA (rgb in [0,1], a = 0.45)
    struct QuadSpec {
        float depth;
        float offsetX;
        float offsetY;
        float halfW;
        float halfH;
        float rotation;
        float color[4];
    };

    // Fixed order FAR -> NEAR. This array order is the only "sorting" in the example: transparent
    // triangles are drawn in exactly this sequence, because alpha blending is order-dependent
    // (src*a + dst*(1-a) does not commute). Q0 sits behind the cube (depth 5.2 > cube's nearest
    // point ~3.17), so the cube's depth test hides its center; Q1..Q4 are all in front of the cube
    // (depths 3.0..1.8 < 3.17) and are spread over its corners so that each covers part of the cube
    // and each overlaps at least one neighbour (visible color mixing in the overlaps; the cube
    // stays readable through the 0.45-alpha layers instead of being buried under four stacked
    // quads). View-space units: at 1280x720 with FOV 0.9 one unit at depth d covers ~745/d pixels,
    // so e.g. Q1 (depth 3.0) is ~210x136 pixels, Q4 (depth 1.8) ~224x144 pixels while the cube's
    // silhouette is ~285 pixels across.
    static constexpr QuadSpec kQuads[5] = {
        {5.2f,  0.000f,  0.000f, 1.400f, 0.980f,  0.15f, {0.65f, 0.30f, 0.95f, 0.45f}}, // Q0 violet, behind cube
        {3.0f,  0.564f,  0.242f, 0.423f, 0.274f,  0.25f, {1.00f, 0.28f, 0.22f, 0.45f}}, // Q1 red,    cube upper-right
        {2.6f,  0.000f,  0.192f, 0.366f, 0.237f, -0.35f, {0.22f, 0.95f, 0.35f, 0.45f}}, // Q2 green,  cube top-center
        {2.2f,  0.310f, -0.177f, 0.325f, 0.207f,  0.40f, {0.28f, 0.46f, 1.00f, 0.45f}}, // Q3 blue,   cube lower-right
        {1.8f, -0.230f, -0.145f, 0.271f, 0.174f, -0.18f, {1.00f, 0.82f, 0.26f, 0.45f}}, // Q4 amber,  cube lower-left
    };

    // Builds the 5 quads (2 triangles = 6 vertices each) in WORLD space, perpendicular to the
    // camera's forward axis. Because every vertex of a quad lies in the plane
    //     P = eye + forward*depth + right*x + up*y
    // its view-space depth is exactly `depth`, so the fixed array order is a correct far->near
    // sort for this static camera. The CPU-side mvp for these vertices is simply P*V (no model
    // transform); the opaque cube instead uses P*V*W with W = RotateY*RotateX (see the demo).
    static std::array<common::VertexPCA, kQuadVertexCount> BuildQuadVertices() {
        const common::float3 eye = CameraEye();
        const common::float3 forward = common::Normalize(CameraTarget() - eye);
        const common::float3 right = common::Normalize(common::Cross(forward, CameraUp()));
        const common::float3 up = common::Cross(right, forward);

        // Two triangles covering [-1,1]^2 in quad-local coordinates (CCW: bottom-left, bottom-right,
        // top-right / bottom-left, top-right, top-left). Winding does not matter for the transparent
        // PSO (CullMode NONE) but is kept consistent.
        static constexpr float kCornerLocal[6][2] = {
            {-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f},
            {-1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f},
        };

        std::array<common::VertexPCA, kQuadVertexCount> vertices{};
        for (int q = 0; q < 5; ++q) {
            const QuadSpec& spec = kQuads[q];
            const common::float3 center = eye + forward * spec.depth +
                                          right * spec.offsetX + up * spec.offsetY;
            const float c = std::cos(spec.rotation);
            const float s = std::sin(spec.rotation);
            for (int v = 0; v < 6; ++v) {
                const float dx = kCornerLocal[v][0] * spec.halfW;
                const float dy = kCornerLocal[v][1] * spec.halfH;
                // Rotate in the view plane (right/up axes), then place at the quad center.
                const float rx = c * dx - s * dy;
                const float ry = s * dx + c * dy;
                const common::float3 world = center + right * rx + up * ry;
                common::VertexPCA& out = vertices[static_cast<std::size_t>(q * 6 + v)];
                out.position[0] = world.x;
                out.position[1] = world.y;
                out.position[2] = world.z;
                out.color[0] = spec.color[0];
                out.color[1] = spec.color[1];
                out.color[2] = spec.color[2];
                out.color[3] = spec.color[3];
            }
        }
        return vertices;
    }

    // UPLOAD-heap buffer for small static geometry (CPU-writable, directly GPU-readable).
    void CreateUploadBuffer(std::uint64_t size, ID3D12Resource** outResource) {
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        HR(m_context->Device()->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(outResource)));
    }

    // =======================================================================
    // 1. Root signature: one parameter, b0 root constants holding mvp (64 bytes = 16 DWORDs);
    //    both PSOs (opaque + transparent) share this root signature and the same 64-byte constant.
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in blending_msaa.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 bytes = sizeof(float4x4)
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; // only the VS reads mvp

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1;
        desc.pParameters = &param;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. 4x MSAA render targets + CPU-only RTV/DSV heaps
    //    * color: RGBA8_UNORM, SampleDesc {4, 0}, ALLOW_RENDER_TARGET, starts in RENDER_TARGET
    //    * depth: D32_FLOAT, SampleDesc {4, 0}, ALLOW_DEPTH_STENCIL, starts in DEPTH_WRITE
    //    A multisampled resource MUST be viewed with the TEXTURE2DMS view dimension (not TEXTURE2D);
    //    the non-MSAA view dimension would fail debug-layer validation against SampleDesc{4,0}.
    //    Depth stays in DEPTH_WRITE for its whole life (never sampled as a shader resource -> no
    //    barrier needed); the color target alternates RENDER_TARGET <-> RESOLVE_SOURCE per frame.
    // =======================================================================
    void CreateMsaaTargetsAndViews() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        // --- MSAA color target ---
        D3D12_RESOURCE_DESC colorDesc{};
        colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        colorDesc.Width = width;
        colorDesc.Height = height;
        colorDesc.DepthOrArraySize = 1;
        colorDesc.MipLevels = 1;
        colorDesc.Format = kMsaaColorFormat;
        colorDesc.SampleDesc = {kSampleCount, 0}; // 4x MSAA: 4 samples per pixel
        colorDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        // Optional D3D12_CLEAR_VALUE: tells the driver the value we clear to every frame. Without
        // it ClearRenderTargetView still clears correctly, but the debug layer warns that the
        // clear may be slower (compressed-clear fast path needs the clear color at creation).
        D3D12_CLEAR_VALUE colorClear{};
        colorClear.Format = kMsaaColorFormat;
        colorClear.Color[0] = common::kClearColor[0];
        colorClear.Color[1] = common::kClearColor[1];
        colorClear.Color[2] = common::kClearColor[2];
        colorClear.Color[3] = common::kClearColor[3];

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &colorDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &colorClear, IID_PPV_ARGS(&m_msaaColor)));

        // --- MSAA depth target ---
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = width;
        depthDesc.Height = height;
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {kSampleCount, 0}; // MUST match the color target / PSO sample count
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = kDepthFormat;
        depthClear.DepthStencil = {1.0f, 0}; // 1.0 = farthest

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear, IID_PPV_ARGS(&m_msaaDepth)));

        // --- RTV heap + MSAA render-target view (TEXTURE2DMS) ---
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)));

        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = kMsaaColorFormat;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        device->CreateRenderTargetView(m_msaaColor.Get(), &rtvDesc, MsaaRtvHandle());

        // --- DSV heap + MSAA depth-stencil view (TEXTURE2DMS) ---
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_msaaDepth.Get(), &dsvDesc, MsaaDsvHandle());

        LOG_INFO("[MSAA] %ux%u targets: color RGBA8_UNORM + depth D32_FLOAT, SampleDesc{%u,0}, RTV/DSV views TEXTURE2DMS (back buffer stays single-sampled; resolved with ResolveSubresource)",
                 width, height, kSampleCount);
    }

    // =======================================================================
    // 3. Vertex/index buffers: cube (indexed) + quads (non-indexed, world-space)
    // =======================================================================
    void CreateBuffers() {
        // --- cube vertex buffer (VertexPCA, 28-byte stride) ---
        const UINT cubeVbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(cubeVbSize, &m_cubeVertexBuffer);
        void* mapped = nullptr;
        HR(m_cubeVertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, cubeVbSize);
        m_cubeVertexBuffer->Unmap(0, nullptr);

        m_cubeVertexBufferView.BufferLocation = m_cubeVertexBuffer->GetGPUVirtualAddress();
        m_cubeVertexBufferView.SizeInBytes = cubeVbSize;
        m_cubeVertexBufferView.StrideInBytes = sizeof(common::VertexPCA); // 28 bytes: float3 + float4

        // --- cube index buffer (uint16) ---
        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;

        // --- transparent quad vertex buffer (30 vertices = 5 quads * 6, far -> near) ---
        const std::array<common::VertexPCA, kQuadVertexCount> quadVertices = BuildQuadVertices();
        const UINT quadVbSize = static_cast<UINT>(sizeof(quadVertices));
        CreateUploadBuffer(quadVbSize, &m_quadVertexBuffer);
        HR(m_quadVertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, quadVertices.data(), quadVbSize);
        m_quadVertexBuffer->Unmap(0, nullptr);

        m_quadVertexBufferView.BufferLocation = m_quadVertexBuffer->GetGPUVirtualAddress();
        m_quadVertexBufferView.SizeInBytes = quadVbSize;
        m_quadVertexBufferView.StrideInBytes = sizeof(common::VertexPCA);

        LOG_INFO("[Blending] geometry: opaque cube 8 vertices + %u indices (half-extent 0.9, alpha 1.0); transparent %u world-space quad vertices (5 quads, alpha 0.45, fixed far->near order: depths 5.2, 3.0, 2.6, 2.2, 1.8)",
                 kCubeIndexCount, kQuadVertexCount);
    }

    // =======================================================================
    // 4. Two PSOs from ONE shader pair (blending_msaa.hlsl) — the difference is all fixed-function
    //    state:
    //
    //    OPAQUE PSO
    //      BlendEnable        = FALSE                     -> writes the cube color unchanged
    //      DepthEnable        = TRUE, DepthFunc = LESS
    //      DepthWriteMask     = ALL                       -> the cube populates the depth buffer
    //      CullMode           = BACK, FrontCCW = TRUE     -> cube faces CCW from outside (depth_test)
    //      AlphaToCoverage    = FALSE
    //      SampleDesc         = {4, 0}, MultisampleEnable = TRUE
    //
    //    TRANSPARENT PSO
    //      BlendEnable        = TRUE                      -> alpha blending is ON
    //      SrcBlend           = SRC_ALPHA, DestBlend = INV_SRC_ALPHA, BlendOp = ADD
    //      SrcBlendAlpha      = SRC_ALPHA, DestBlendAlpha = INV_SRC_ALPHA, BlendOpAlpha = ADD
    //      RenderTargetWriteMask = RGBA                   -> all four channels written
    //      DepthEnable        = TRUE, DepthFunc = LESS    -> hidden-by-cube quads still get rejected
    //      DepthWriteMask     = ZERO                      -> transparent quads NEVER write depth!
    //      CullMode           = NONE                      -> quads are view-aligned; both sides visible
    //      AlphaToCoverage    = FALSE                     -> alpha drives blending, not the MSAA mask
    //      SampleDesc         = {4, 0}, MultisampleEnable = TRUE
    //
    //    Why transparent draws come AFTER all opaque draws:
    //      Blending reads the destination pixel (the render target) and combines it with the source.
    //      If an opaque object were drawn after a transparent one, it would simply overwrite the
    //      blended result (blending is OFF for opaque) instead of appearing behind it. Drawing all
    //      opaque geometry first fills both color and depth for every pixel; then every transparent
    //      fragment can be tested against that final depth and blended over the final opaque color.
    //    Why transparent geometry has depth test ON but depth write OFF:
    //      Test ON rejects transparent fragments behind the opaque cube (depth test); write OFF
    //      prevents a nearer transparent quad from marking the depth buffer and thereby culling the
    //      other transparent quads behind it — transparent surfaces must not occlude each other via
    //      depth; their ordering is handled by the back-to-front draw order instead.
    //    Why AlphaToCoverage is OFF:
    //      Alpha-to-coverage turns the pixel shader's alpha output into an MSAA coverage mask (and
    //      is meant for cutout foliage with blending typically disabled). Here we want the blend
    //      equation to use alpha; keeping A2C off also guarantees the 4x MSAA edges come purely
    //      from geometric coverage, which is what the quads' diagonal edges demonstrate.
    // =======================================================================
    void CreatePipelineStates() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.ps.cso");
        ID3D12Device* device = m_context->Device();

        // Common setup for both PSOs.
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};
        desc.InputLayout = common::VertexPCAInputLayout(); // POSITION float3 + COLOR float4
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.RasterizerState.FrontCounterClockwise = TRUE;
        desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = TRUE; // MSAA rasterization
        desc.RasterizerState.AntialiasedLineEnable = FALSE;
        desc.RasterizerState.ForcedSampleCount = 0;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        desc.BlendState.AlphaToCoverageEnable = FALSE; // see "Why AlphaToCoverage is OFF" above
        desc.BlendState.IndependentBlendEnable = FALSE;

        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        desc.DepthStencilState.StencilEnable = FALSE;
        desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        D3D12_DEPTH_STENCILOP_DESC keepOp{};
        keepOp.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.DepthStencilState.FrontFace = keepOp;
        desc.DepthStencilState.BackFace = keepOp;

        desc.NodeMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc = {kSampleCount, 0}; // 4x MSAA: must match the RTV/DSV textures
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = kMsaaColorFormat;
        desc.DSVFormat = kDepthFormat;
        desc.pRootSignature = m_rootSignature.Get();

        // -------- OPAQUE PSO: blending off, depth write on, back-face culling --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC opaque = desc;
            D3D12_RENDER_TARGET_BLEND_DESC& rt = opaque.BlendState.RenderTarget[0];
            rt.BlendEnable = FALSE;
            rt.LogicOpEnable = FALSE;
            rt.SrcBlend = D3D12_BLEND_ONE;
            rt.DestBlend = D3D12_BLEND_ZERO;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

            opaque.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            opaque.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;

            HR(device->CreateGraphicsPipelineState(&opaque, IID_PPV_ARGS(&m_opaquePipelineState)));
        }

        // -------- TRANSPARENT PSO: alpha blending, depth write off, no culling --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC transparentPs = desc;
            D3D12_RENDER_TARGET_BLEND_DESC& rt = transparentPs.BlendState.RenderTarget[0];
            rt.BlendEnable = TRUE;
            rt.LogicOpEnable = FALSE;
            // out.rgb = src.rgb * src.a + dst.rgb * (1 - src.a)
            rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            // Alpha channel follows the same equation (out.a = src.a*src.a + dst.a*(1-src.a)); the
            // window does not display alpha, but keeping it symmetric matches the Vulkan twin.
            rt.SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA;
            rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

            transparentPs.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            transparentPs.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;

            HR(device->CreateGraphicsPipelineState(&transparentPs, IID_PPV_ARGS(&m_transparentPipelineState)));
        }

        LOG_INFO("PSOs created (1 shader pair: blending_msaa.vs %zu B / .ps %zu B; 4x MSAA SampleDesc{4,0}; opaque: blend OFF, depth write ALL, cull BACK; transparent: SRC_ALPHA/INV_SRC_ALPHA + ADD, depth write ZERO, cull NONE)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_opaquePipelineState;
    ComPtr<ID3D12PipelineState> m_transparentPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_msaaColor;
    ComPtr<ID3D12Resource> m_msaaDepth;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    ComPtr<ID3D12Resource> m_cubeVertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_cubeVertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};
    ComPtr<ID3D12Resource> m_quadVertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_quadVertexBufferView{};

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo