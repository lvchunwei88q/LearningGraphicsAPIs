// ---------------------------------------------------------------------------
// [Deferred MRT] D3D12 resources — creation and one-time setup
//
// Everything created once in Init():
//   1. G-buffer root signature: one b0 root constant block of 32 DWORDs (128 bytes = mvp + world),
//      visible to VERTEX | PIXEL, plus ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
//   2. Lighting root signature: t0..t2 SRV descriptor table (albedo, normal, depth) in PIXEL +
//      static sampler s0 (POINT + CLAMP), no constants.
//   3. G-buffer MRT targets (context.Width() x context.Height(), DEFAULT heap):
//        albedo : R8G8B8A8_UNORM,       initial RENDER_TARGET, ALLOW_RENDER_TARGET
//        normal : R16G16B16A16_FLOAT,   initial RENDER_TARGET, ALLOW_RENDER_TARGET
//        depth  : D32_FLOAT,            initial DEPTH_WRITE,   ALLOW_DEPTH_STENCIL
//      RTV heap: 2 non-shader-visible descriptors (albedo, normal)
//      DSV heap: 1 non-shader-visible descriptor (depth)
//      SRV heap: 3 SHADER_VISIBLE descriptors — albedo, normal, and an R32_FLOAT SRV view of the
//                SAME D32_FLOAT depth texture (the lighting pass reads depth as t2)
//   4. Cube vertex/index buffers (8 x VertexPC + 36 uint16 indices, identical to depth_test).
//   5. Two PSOs:
//        gbuffer  -> NumRenderTargets 2: RTVFormats[0] = R8G8B8A8_UNORM,
//                    RTVFormats[1] = R16G16B16A16_FLOAT, DSVFormat = D32_FLOAT,
//                    BACK culling + FrontCounterClockwise TRUE + LESS depth test/write
//        lighting -> RTVFormats[0] = back-buffer format, DSVFormat = UNKNOWN, depth test OFF,
//                    CULL NONE, empty input layout (SV_VertexID fullscreen triangle)
//
// Resource states across one frame (G-buffer pass -> lighting pass -> next frame):
//   albedo : RENDER_TARGET -(barrier)-> PIXEL_SHADER_RESOURCE -(barrier)-> RENDER_TARGET
//   normal : RENDER_TARGET -(barrier)-> PIXEL_SHADER_RESOURCE -(barrier)-> RENDER_TARGET
//   depth  : DEPTH_WRITE   -(barrier)-> PIXEL_SHADER_RESOURCE -(barrier)-> DEPTH_WRITE
//   back buffer : PRESENT  -(barrier)-> RENDER_TARGET          -(barrier)-> PRESENT
// The depth transition is the key difference from render_to_texture: that example's depth was
// DSV-only and stayed DEPTH_WRITE forever; here pass 2 samples it, so it must move to
// PIXEL_SHADER_RESOURCE and later back to DEPTH_WRITE before the next frame's depth pass.
//
// D3D12 <-> Vulkan mapping for the new concepts:
//   two RTVs + SV_Target0/1                              <-> two VkImage color attachments + MRT subpass
//   DXGI_FORMAT_R16G16B16A16_FLOAT normal target         <-> VK_FORMAT_R16G16B16A16_SFLOAT color attachment
//   DXGI_FORMAT_R32_FLOAT SRV over D32_FLOAT depth       <-> VkImageView of the D32_FLOAT image used as SAMPLED_IMAGE
//   RENDER_TARGET -> PIXEL_SHADER_RESOURCE               <-> COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   DEPTH_WRITE -> PIXEL_SHADER_RESOURCE                 <-> DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   descriptor table t0..t2 + static sampler s0          <-> set 0 bindings 0..2 SAMPLED_IMAGE + binding 3 SAMPLER
//   b0 root constants 128B (mvp + world)                 <-> push constants 128B, VERTEX | FRAGMENT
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

class DeferredMrtResources {
public:
    static constexpr DXGI_FORMAT kAlbedoFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr DXGI_FORMAT kNormalFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
    static constexpr UINT kGbufferTargetCount = 2;
    static constexpr UINT kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 cube corners + per-vertex colors identical to depth_test: the G-buffer pass is the same
    // rotating cube, only now it writes albedo/normal MRT attachments plus depth.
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
        CreateGbufferRootSignature();
        CreateLightingRootSignature();
        CreateGbufferTargets();
        CreateGeometry();
        CreatePipelineStates();
        CreateCommandList();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_lightingPipelineState.Reset();
        m_gbufferPipelineState.Reset();
        m_lightingRootSignature.Reset();
        m_gbufferRootSignature.Reset();
        m_srvHeap.Reset();
        m_dsvHeap.Reset();
        m_rtvHeap.Reset();
        m_depthBuffer.Reset();
        m_normalTarget.Reset();
        m_albedoTarget.Reset();
        m_indexBuffer.Reset();
        m_vertexBuffer.Reset();
        m_vsLightingBytecode.clear();
        m_psLightingBytecode.clear();
        m_vsGbufferBytecode.clear();
        m_psGbufferBytecode.clear();
        m_context = nullptr;
    }

    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    // --- G-buffer pass (pass 1: cube -> albedo + normal + depth) ---
    ID3D12RootSignature* GbufferRootSignature() const { return m_gbufferRootSignature.Get(); }
    ID3D12PipelineState* GbufferPipelineState() const { return m_gbufferPipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE AlbedoRtvHandle() const { return RtvHandle(0); }
    D3D12_CPU_DESCRIPTOR_HANDLE NormalRtvHandle() const { return RtvHandle(1); }
    D3D12_CPU_DESCRIPTOR_HANDLE DepthDsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    ID3D12Resource* AlbedoTarget() const { return m_albedoTarget.Get(); }
    ID3D12Resource* NormalTarget() const { return m_normalTarget.Get(); }
    ID3D12Resource* DepthBuffer() const { return m_depthBuffer.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

    // --- lighting pass (pass 2: G-buffer SRVs -> back buffer) ---
    ID3D12RootSignature* LightingRootSignature() const { return m_lightingRootSignature.Get(); }
    ID3D12PipelineState* LightingPipelineState() const { return m_lightingPipelineState.Get(); }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE GbufferSrvTableHandle() const {
        return m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    }

private:
    D3D12_CPU_DESCRIPTOR_HANDLE RtvHandle(UINT index) const {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * m_rtvIncrement;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpuHandle(UINT index) const {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * m_srvIncrement;
        return handle;
    }

    // UPLOAD heap for the tiny static cube buffers (192 B vertices + 72 B indices); written once.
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
    // 1a. G-buffer root signature: one b0 parameter with 32 DWORDs (128 bytes = mvp + world),
    //     visible to both the VS (mvp) and the PS (world for the face normal).
    // =======================================================================
    void CreateGbufferRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in deferred_mrt_gbuffer.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 32; // 32 * 4 = 128 bytes = 2 float4x4
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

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
            IID_PPV_ARGS(&m_gbufferRootSignature)));
    }

    // =======================================================================
    // 1b. Lighting root signature: descriptor table with 3 SRVs (t0 albedo, t1 normal, t2 depth)
    //     + static sampler s0 (POINT + CLAMP), PIXEL stage.
    // =======================================================================
    void CreateLightingRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 3; // t0..t2 in deferred_mrt_lighting.hlsl
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &srvRange;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        // POINT + CLAMP: the lighting pass is a 1:1 fullscreen lookup of G-buffer texels.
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
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_lightingRootSignature)));
    }

    // =======================================================================
    // 2. G-buffer targets (albedo + normal + depth) and all their views
    // =======================================================================
    void CreateGbufferTargets() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        // --- albedo target: R8G8B8A8_UNORM, initial RENDER_TARGET ---
        D3D12_RESOURCE_DESC albedoDesc{};
        albedoDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        albedoDesc.Width = width;
        albedoDesc.Height = height;
        albedoDesc.DepthOrArraySize = 1;
        albedoDesc.MipLevels = 1;
        albedoDesc.Format = kAlbedoFormat;
        albedoDesc.SampleDesc = {1, 0};
        albedoDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        albedoDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE albedoClear{};
        albedoClear.Format = kAlbedoFormat;
        albedoClear.Color[0] = 0.08f;
        albedoClear.Color[1] = 0.10f;
        albedoClear.Color[2] = 0.14f;
        albedoClear.Color[3] = 1.0f;

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &albedoDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &albedoClear,
            IID_PPV_ARGS(&m_albedoTarget)));

        // --- normal target: R16G16B16A16_FLOAT, initial RENDER_TARGET, cleared to +Z ---
        D3D12_RESOURCE_DESC normalDesc = albedoDesc;
        normalDesc.Format = kNormalFormat;

        D3D12_CLEAR_VALUE normalClear{};
        normalClear.Format = kNormalFormat;
        normalClear.Color[0] = 0.0f;
        normalClear.Color[1] = 0.0f;
        normalClear.Color[2] = 1.0f; // encoded +Z normal for background pixels
        normalClear.Color[3] = 1.0f;

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &normalDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &normalClear,
            IID_PPV_ARGS(&m_normalTarget)));

        // --- depth target: D32_FLOAT, initial DEPTH_WRITE; later sampled as R32_FLOAT SRV ---
        D3D12_RESOURCE_DESC depthDesc = albedoDesc;
        depthDesc.Format = kDepthFormat;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = kDepthFormat;
        depthClear.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear,
            IID_PPV_ARGS(&m_depthBuffer)));

        // --- RTV heap: 2 CPU-only descriptors (albedo, normal) ---
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = kGbufferTargetCount;
        rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)));
        m_rtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        // Standard texture2D RTVs: format matches the resource, alpha 1.
        D3D12_RENDER_TARGET_VIEW_DESC albedoRtvDesc{};
        albedoRtvDesc.Format = kAlbedoFormat;
        albedoRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(m_albedoTarget.Get(), &albedoRtvDesc, RtvHandle(0));

        D3D12_RENDER_TARGET_VIEW_DESC normalRtvDesc{};
        normalRtvDesc.Format = kNormalFormat;
        normalRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(m_normalTarget.Get(), &normalRtvDesc, RtvHandle(1));

        // --- DSV heap: 1 CPU-only descriptor ---
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, DepthDsvHandle());

        // --- SRV heap: 3 SHADER_VISIBLE descriptors: t0 albedo, t1 normal, t2 depth ---
        D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
        srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeapDesc.NumDescriptors = 3;
        srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)));
        m_srvIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_SHADER_RESOURCE_VIEW_DESC albedoSrvDesc{};
        albedoSrvDesc.Format = kAlbedoFormat;
        albedoSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        albedoSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        albedoSrvDesc.Texture2D.MostDetailedMip = 0;
        albedoSrvDesc.Texture2D.MipLevels = 1;
        albedoSrvDesc.Texture2D.PlaneSlice = 0;
        albedoSrvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_albedoTarget.Get(), &albedoSrvDesc, SrvCpuHandle(0));

        D3D12_SHADER_RESOURCE_VIEW_DESC normalSrvDesc = albedoSrvDesc;
        normalSrvDesc.Format = kNormalFormat;
        device->CreateShaderResourceView(m_normalTarget.Get(), &normalSrvDesc, SrvCpuHandle(1));

        // A typed SRV over a depth resource MUST use R32_FLOAT (not D32_FLOAT) in D3D12. In
        // Vulkan the matching view keeps the depth format and sets VK_IMAGE_ASPECT_DEPTH_BIT.
        D3D12_SHADER_RESOURCE_VIEW_DESC depthSrvDesc = albedoSrvDesc;
        depthSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateShaderResourceView(m_depthBuffer.Get(), &depthSrvDesc, SrvCpuHandle(2));

        LOG_INFO("[DeferredMRT] G-buffer %ux%u albedo R8G8B8A8_UNORM + normal R16G16B16A16_FLOAT + D32_FLOAT depth ready; 2 RTVs, 1 DSV, 3 SRVs (albedo/normal/depth as R32_FLOAT)",
                 width, height);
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
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPC);

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;
    }

    static void DisableBlend(D3D12_RENDER_TARGET_BLEND_DESC& rt) {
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
    }

    // =======================================================================
    // 4. Two PSOs: MRT G-buffer pass and fullscreen lighting pass
    // =======================================================================
    void CreatePipelineStates() {
        m_vsGbufferBytecode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_gbuffer.vs.cso");
        m_psGbufferBytecode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_gbuffer.ps.cso");
        m_vsLightingBytecode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_lighting.vs.cso");
        m_psLightingBytecode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_lighting.ps.cso");

        // -------- G-buffer PSO: cube -> 2 color attachments + depth --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsGbufferBytecode.data(), m_vsGbufferBytecode.size()};
            desc.PS = {m_psGbufferBytecode.data(), m_psGbufferBytecode.size()};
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

            desc.BlendState.AlphaToCoverageEnable = FALSE;
            desc.BlendState.IndependentBlendEnable = FALSE;
            // Fill every enabled target slot with valid disabled-blend values for the debug layer.
            for (UINT i = 0; i < kGbufferTargetCount; ++i) {
                DisableBlend(desc.BlendState.RenderTarget[i]);
            }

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
            desc.NumRenderTargets = kGbufferTargetCount;
            desc.RTVFormats[0] = kAlbedoFormat;
            desc.RTVFormats[1] = kNormalFormat;
            desc.DSVFormat = kDepthFormat;
            desc.pRootSignature = m_gbufferRootSignature.Get();

            HR(m_context->Device()->CreateGraphicsPipelineState(
                &desc, IID_PPV_ARGS(&m_gbufferPipelineState)));
        }

        // -------- Lighting PSO: fullscreen triangle -> back buffer --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsLightingBytecode.data(), m_vsLightingBytecode.size()};
            desc.PS = {m_psLightingBytecode.data(), m_psLightingBytecode.size()};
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

            desc.BlendState.AlphaToCoverageEnable = FALSE;
            desc.BlendState.IndependentBlendEnable = FALSE;
            DisableBlend(desc.BlendState.RenderTarget[0]);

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
            desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
            desc.pRootSignature = m_lightingRootSignature.Get();

            HR(m_context->Device()->CreateGraphicsPipelineState(
                &desc, IID_PPV_ARGS(&m_lightingPipelineState)));
        }

        LOG_INFO("PSO created (G-buffer pass -> 2 MRTs R8G8B8A8_UNORM + R16G16B16A16_FLOAT + D32_FLOAT depth; lighting pass -> back buffer, 3 SRVs + POINT/CLAMP sampler, no depth)");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_gbufferRootSignature;
    ComPtr<ID3D12RootSignature> m_lightingRootSignature;
    ComPtr<ID3D12PipelineState> m_gbufferPipelineState;
    ComPtr<ID3D12PipelineState> m_lightingPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_albedoTarget;
    ComPtr<ID3D12Resource> m_normalTarget;
    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;
    UINT m_rtvIncrement = 0;
    UINT m_srvIncrement = 0;

    std::vector<std::uint8_t> m_vsGbufferBytecode;
    std::vector<std::uint8_t> m_psGbufferBytecode;
    std::vector<std::uint8_t> m_vsLightingBytecode;
    std::vector<std::uint8_t> m_psLightingBytecode;
};

} // namespace demo