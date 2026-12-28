// ---------------------------------------------------------------------------
// [Render To Texture] D3D12 resources — creation and one-time setup
//
// Split from RenderToTextureDemo.h (same pattern as TextureSamplingResources.h /
// InstancingResources.h): this file owns everything created once in Init():
//   1. Scene root signature: b0 root constants = 64-byte mvp (same as depth_test)
//      + ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
//   2. Present root signature: t0 SRV descriptor table + static sampler s0 (POINT + CLAMP);
//      no constants at all.
//   3. Offscreen color target + depth target + their descriptor heaps:
//        color: R8G8B8A8_UNORM, context.Width() x context.Height(), DEFAULT heap,
//               initial state RENDER_TARGET, ALLOW_RENDER_TARGET, clear value = kClearColor
//        depth: D32_FLOAT, same size, DEFAULT heap, initial state DEPTH_WRITE, ALLOW_DEPTH_STENCIL
//        RTV  : 1 non-shader-visible descriptor pointing at the offscreen color texture
//        DSV  : 1 non-shader-visible descriptor pointing at the offscreen depth texture
//        SRV  : 1 SHADER_VISIBLE descriptor for the SAME offscreen color texture (the present pass
//               reads it as t0). One texture, two views (RTV for pass 1, SRV for pass 2).
//   4. Cube vertex/index buffers (8 x VertexPC + 36 uint16 indices, identical to depth_test).
//   5. Two PSOs:
//        scene   -> RTVFormats[0] = R8G8B8A8_UNORM, DSVFormat = D32_FLOAT,
//                   BACK culling + FrontCounterClockwise TRUE + LESS depth test/write
//        present -> RTVFormats[0] = kBackBufferFormat, DSVFormat = UNKNOWN, depth test OFF,
//                   CULL NONE (fullscreen triangle), InputLayout empty (SV_VertexID only)
//
// Lifetime of the offscreen target:
//   Created once in Init() and kept for the whole run, because the window is fixed at 1280x720
//   and this project does not implement swap-chain / resize recreation yet. A window resize
//   would require releasing and recreating the color texture, depth texture, RTV, DSV and SRV
//   (all grouped in CreateOffscreenTargets so that work stays in one place). Shutdown() is
//   called after WaitForGpu(), so the GPU is idle and every resource is safe to release.
//
// Resource states across one frame (pass 1 -> pass 2 -> next frame):
//   offscreen color : RENDER_TARGET -(barrier)-> PIXEL_SHADER_RESOURCE -(barrier)-> RENDER_TARGET
//   back buffer     : PRESENT -(barrier)-> RENDER_TARGET -(barrier)-> PRESENT
//   offscreen depth : stays DEPTH_WRITE the whole time (only ever used as a DSV; same as
//                     depth_test's reasoning — no transition is needed until its usage changes)
//
// D3D12 <-> Vulkan mapping for the new concepts:
//   offscreen RGBA8 texture + RTV + separate D32 depth/DSV  <-> VkImage color + VkImageView + VkImage depth + VkImageView
//   RENDER_TARGET <-> COLOR_ATTACHMENT_OPTIMAL              <-> VkImageMemoryBarrier (render pass / pipeline barrier)
//   PIXEL_SHADER_RESOURCE <-> SHADER_READ_ONLY_OPTIMAL      <-> VkImageMemoryBarrier (render pass / pipeline barrier)
//   SRV descriptor (t0) + static sampler (s0 POINT/CLAMP)  <-> VkDescriptorSet set 0: binding 0 SAMPLED_IMAGE, binding 1 SAMPLER
//   present DrawInstanced(3, 1, 0, 0) without vertex input <-> vkCmdDraw(3, 1, 0, 0), empty vertex input state
//   b0 root constants 64B (scene pass only)                 <-> push constants 64B, VERTEX stage
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class RenderToTextureResources {
public:
    static constexpr DXGI_FORMAT kOffscreenFormat = DXGI_FORMAT_R8G8B8A8_UNORM; // RGBA8 offscreen color
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;          // offscreen depth (same as depth_test)
    static constexpr UINT kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 cube corners + per-vertex colors identical to depth_test: the scene pass is the same
    // rotating cube, only the render target differs (offscreen RGBA8 instead of the back buffer).
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.0f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 uint16 indices, every face CCW from outside (same as depth_test; FrontCounterClockwise = TRUE).
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateSceneRootSignature();
        CreatePresentRootSignature();
        CreateOffscreenTargets();
        CreateGeometry();
        CreatePipelineStates();
        CreateCommandList();
    }

    // Resets the demo command list for this frame slot. A reset command list forgets its root
    // signatures, PSOs and descriptor heaps, so RenderToTextureDemo.h binds them per pass.
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_presentPipelineState.Reset();
        m_scenePipelineState.Reset();
        m_presentRootSignature.Reset();
        m_sceneRootSignature.Reset();
        m_srvHeap.Reset();
        m_dsvHeap.Reset();
        m_rtvHeap.Reset();
        m_depthBuffer.Reset();
        m_offscreenColor.Reset();
        m_indexBuffer.Reset();
        m_vertexBuffer.Reset();
        m_vsSceneBytecode.clear();
        m_psSceneBytecode.clear();
        m_vsPresentBytecode.clear();
        m_psPresentBytecode.clear();
        m_context = nullptr;
    }

    // --- scene pass (pass 1: cube -> offscreen) ---
    ID3D12RootSignature* SceneRootSignature() const { return m_sceneRootSignature.Get(); }
    ID3D12PipelineState* ScenePipelineState() const { return m_scenePipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE OffscreenRtvHandle() const { return m_rtvHeap->GetCPUDescriptorHandleForHeapStart(); }
    D3D12_CPU_DESCRIPTOR_HANDLE OffscreenDsvHandle() const { return m_dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
    ID3D12Resource* OffscreenColor() const { return m_offscreenColor.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

    // --- present pass (pass 2: offscreen SRV -> back buffer) ---
    ID3D12RootSignature* PresentRootSignature() const { return m_presentRootSignature.Get(); }
    ID3D12PipelineState* PresentPipelineState() const { return m_presentPipelineState.Get(); }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE OffscreenSrvTableHandle() const { return m_srvHeap->GetGPUDescriptorHandleForHeapStart(); }

private:
    // UPLOAD heap for the tiny static cube buffers (96 B vertices + 72 B indices); written once.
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
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(outResource)));
    }

    // =======================================================================
    // 1a. Scene root signature: exactly depth_test's — one b0 root constant block of 16 DWORDs
    //     (64 bytes = float4x4 mvp), visible to the vertex shader only.
    // =======================================================================
    void CreateSceneRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in render_to_texture_scene.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 bytes = sizeof(float4x4)
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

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
            IID_PPV_ARGS(&m_sceneRootSignature)));
    }

    // =======================================================================
    // 1b. Present root signature: NO constants, just the offscreen texture and its sampler:
    //     - root parameter 0: descriptor table with one SRV (t0) in the PIXEL stage
    //                         <-> Vulkan descriptor set 0, binding 0 (SAMPLED_IMAGE)
    //     - static sampler s0: POINT filtering + CLAMP addressing, PIXEL stage
    //                         <-> Vulkan VkSampler at descriptor set 0, binding 1 (SAMPLER)
    //     D3D12 bakes static samplers into the root signature (no sampler heap, no bind call);
    //     Vulkan writes a VkSampler object into its descriptor set.
    // =======================================================================
    void CreatePresentRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0; // register(t0) in render_to_texture_present.hlsl
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &srvRange;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        // POINT + CLAMP: 1:1 fullscreen copy (see render_to_texture_present.hlsl for the reasoning).
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0; // register(s0)
        sampler.RegisterSpace = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1;
        desc.pParameters = &param;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        // The present PSO's input layout is empty (vertex id only), but keeping the flag makes the
        // root signature consistent with the scene one and harmless.
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_presentRootSignature)));
    }

    // =======================================================================
    // 2. Offscreen color + depth targets and their views
    //    The offscreen color texture is NOT the swap-chain back buffer: it lives in DEFAULT heap,
    //    is created in RENDER_TARGET state (it is never a copy destination), and gets TWO views
    //    over the same GPU memory:
    //      * RTV (pass 1 writes it as the render target)
    //      * SRV (pass 2 reads it as a sampled texture in the pixel shader)
    //    The offscreen depth buffer gives the cube its own depth test inside pass 1 only; pass 2
    //    does not bind or need any depth buffer.
    // =======================================================================
    void CreateOffscreenTargets() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        // --- color target: RGBA8_UNORM, initial state RENDER_TARGET, clear to kClearColor ---
        D3D12_RESOURCE_DESC colorDesc{};
        colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        colorDesc.Width = width;
        colorDesc.Height = height;
        colorDesc.DepthOrArraySize = 1;
        colorDesc.MipLevels = 1;
        colorDesc.Format = kOffscreenFormat;
        colorDesc.SampleDesc = {1, 0};
        colorDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE colorClear{};
        colorClear.Format = kOffscreenFormat;
        for (int i = 0; i < 4; ++i) {
            colorClear.Color[i] = common::kClearColor[i];
        }

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &colorDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &colorClear, IID_PPV_ARGS(&m_offscreenColor)));

        // RTV heap (CPU-only, not shader-visible) + RTV over the offscreen color texture.
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)));
        device->CreateRenderTargetView(m_offscreenColor.Get(), nullptr, OffscreenRtvHandle());

        // --- depth target: D32_FLOAT, same size, DEPTH_WRITE-only lifetime ---
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = width;
        depthDesc.Height = height;
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = kDepthFormat;
        depthClear.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear, IID_PPV_ARGS(&m_depthBuffer)));

        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, OffscreenDsvHandle());

        // --- SRV over the SAME offscreen color texture, in a SHADER_VISIBLE CBV/SRV/UAV heap ---
        D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
        srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeapDesc.NumDescriptors = 1;
        srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)));

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = kOffscreenFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_offscreenColor.Get(), &srvDesc,
                                         m_srvHeap->GetCPUDescriptorHandleForHeapStart());

        LOG_INFO("[RenderToTexture] offscreen %ux%u R8G8B8A8_UNORM (DEFAULT heap, initial RENDER_TARGET) + %s depth ready; RTV + DSV + SRV (one texture, two views); present sampler POINT+CLAMP",
                 width, height, "D32_FLOAT");
    }

    // =======================================================================
    // 3. Cube geometry: 8 x VertexPC (192 bytes) + 36 uint16 indices (72 bytes), same as depth_test
    // =======================================================================
    void CreateGeometry() {
        const UINT vbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPC); // 24 bytes: float3 pos + float3 color

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;
    }

    // =======================================================================
    // 4. Two PSOs, one per pass
    //    Scene PSO  : output format R8G8B8A8_UNORM + D32 depth; same rasterizer/depth state as
    //                 depth_test (BACK culling, CCW front, LESS depth test + write).
    //    Present PSO: output format = back-buffer format; depth OFF and DSVFormat UNKNOWN (the
    //                 fullscreen triangle has no depth test and never reads/writes depth); culling
    //                 NONE; empty input layout because VSMain only uses SV_VertexID.
    // =======================================================================
    void CreatePipelineStates() {
        m_vsSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.vs.cso");
        m_psSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.ps.cso");
        m_vsPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.cso");
        m_psPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.cso");

        // -------- scene PSO (cube -> offscreen RGBA8 + D32 depth) --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsSceneBytecode.data(), m_vsSceneBytecode.size()};
            desc.PS = {m_psSceneBytecode.data(), m_psSceneBytecode.size()};
            desc.InputLayout = common::VertexPCInputLayout();
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

            desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
            desc.RasterizerState.FrontCounterClockwise = TRUE;
            desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
            desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
            desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
            desc.RasterizerState.DepthClipEnable = TRUE;
            desc.RasterizerState.MultisampleEnable = FALSE;
            desc.RasterizerState.AntialiasedLineEnable = FALSE;
            desc.RasterizerState.ForcedSampleCount = 0;
            desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

            D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.BlendState.RenderTarget[0];
            desc.BlendState.AlphaToCoverageEnable = FALSE;
            desc.BlendState.IndependentBlendEnable = FALSE;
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

            desc.DepthStencilState.DepthEnable = TRUE;
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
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
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = kOffscreenFormat;
            desc.DSVFormat = kDepthFormat;
            desc.pRootSignature = m_sceneRootSignature.Get();

            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_scenePipelineState)));
        }

        // -------- present PSO (fullscreen triangle: offscreen SRV -> back buffer) --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsPresentBytecode.data(), m_vsPresentBytecode.size()};
            desc.PS = {m_psPresentBytecode.data(), m_psPresentBytecode.size()};
            // Empty input layout: VSMain builds the fullscreen triangle from SV_VertexID, so no
            // vertex buffer is bound and no input elements are declared.
            desc.InputLayout = {nullptr, 0};
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

            desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            desc.RasterizerState.FrontCounterClockwise = FALSE;
            desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
            desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
            desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
            desc.RasterizerState.DepthClipEnable = TRUE;
            desc.RasterizerState.MultisampleEnable = FALSE;
            desc.RasterizerState.AntialiasedLineEnable = FALSE;
            desc.RasterizerState.ForcedSampleCount = 0;
            desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

            D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.BlendState.RenderTarget[0];
            desc.BlendState.AlphaToCoverageEnable = FALSE;
            desc.BlendState.IndependentBlendEnable = FALSE;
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

            // Present pass has NO depth buffer at all: the fullscreen triangle is drawn directly in
            // clip space (z = 0), every pixel is covered exactly once, and the final color is just
            // the sampled offscreen texel — depth testing would change nothing.
            desc.DepthStencilState.DepthEnable = FALSE;
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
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
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
            desc.DSVFormat = DXGI_FORMAT_UNKNOWN; // no depth attachment in the present pass
            desc.pRootSignature = m_presentRootSignature.Get();

            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_presentPipelineState)));
        }

        LOG_INFO("PSO created (scene pass -> offscreen R8G8B8A8_UNORM + D32_FLOAT depth, back-face culling; present pass -> back buffer, SV_VertexID fullscreen triangle, no depth)");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    // Two root signatures + two PSOs (one pair per pass).
    ComPtr<ID3D12RootSignature> m_sceneRootSignature;
    ComPtr<ID3D12RootSignature> m_presentRootSignature;
    ComPtr<ID3D12PipelineState> m_scenePipelineState;
    ComPtr<ID3D12PipelineState> m_presentPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    // Scene cube geometry.
    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    // Offscreen target: color texture + RTV + SRV, depth texture + DSV.
    ComPtr<ID3D12Resource> m_offscreenColor;
    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;

    std::vector<std::uint8_t> m_vsSceneBytecode;
    std::vector<std::uint8_t> m_psSceneBytecode;
    std::vector<std::uint8_t> m_vsPresentBytecode;
    std::vector<std::uint8_t> m_psPresentBytecode;
};

} // namespace demo