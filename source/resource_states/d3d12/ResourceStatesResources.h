// ---------------------------------------------------------------------------
// [Resource States] D3D12 resources — creation and one-time setup
//
// Everything created once in Init():
//   1. Scene root signature: b0 root constants of 16 DWORDs (64 bytes = float4x4 mvp), VERTEX,
//      ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
//   2. Display root signature: t0 SRV descriptor table (PIXEL) + static sampler s0
//      (POINT + CLAMP, PIXEL), ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
//   3. Compute root signature: b0 root constants of 2 DWORDs (uint width, uint height) + u0 UAV
//      descriptor table; no static samplers, no input-layout flag (compute only).
//   4. Textures (context.Width() x context.Height()):
//        offscreen  : R8G8B8A8_UNORM, DEFAULT heap, ALLOW_RENDER_TARGET | ALLOW_UNORDERED_ACCESS,
//                     initial state RENDER_TARGET. This is the one texture that walks the full
//                     state cycle every frame:
//                       RENDER_TARGET
//                         -> PIXEL_SHADER_RESOURCE  (display pass 1 samples it)
//                         -> COPY_SOURCE            (copy to copyTarget)
//                         -> UNORDERED_ACCESS       (compute shader writes it through u0)
//                         -> PIXEL_SHADER_RESOURCE  (final display samples it)
//                         -> RENDER_TARGET          (back to initial state for next frame)
//        copyTarget : R8G8B8A8_UNORM, DEFAULT heap, no special flags, initial state COPY_DEST.
//                     Only ever a CopyTextureRegion destination, so it stays COPY_DEST across
//                     frames (no transition needed; D3D12 requires COPY_DEST at the copy).
//        depth      : D32_FLOAT, DEFAULT heap, ALLOW_DEPTH_STENCIL, initial state DEPTH_WRITE.
//                     Only used by the scene pass's DSV, so it stays DEPTH_WRITE forever.
//      RTV heap: 1 CPU-only descriptor (offscreen)
//      DSV heap: 1 CPU-only descriptor (depth)
//      SRV/UAV heap: 2 SHADER_VISIBLE descriptors — index 0 = SRV of offscreen
//                    (R8G8B8A8_UNORM), index 1 = UAV of offscreen (R8G8B8A8_UNORM, 2D, mip 0).
//   5. Cube geometry: 8 x VertexPC + 36 uint16 indices, identical to depth_test.
//   6. Three PSOs:
//        scene   : RTVFormats[0] = R8G8B8A8_UNORM, DSVFormat = D32_FLOAT, BACK cull + CCW,
//                  LESS depth test/write, VertexPC input layout
//        display : RTVFormats[0] = back-buffer format, DSV UNKNOWN, depth OFF, CULL NONE,
//                  empty input layout (SV_VertexID fullscreen triangle)
//        compute : CS = resource_states_compute.cs.cso, root = compute root signature
//
// D3D12 <-> Vulkan mapping for the new concepts:
//   RENDER_TARGET -> PIXEL_SHADER_RESOURCE       <-> COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> COPY_SOURCE         <-> SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL
//   COPY_SOURCE -> UNORDERED_ACCESS              <-> TRANSFER_SRC_OPTIMAL -> GENERAL
//   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE    <-> GENERAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> RENDER_TARGET       <-> SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL
//   CopyTextureRegion(offscreen -> copyTarget)   <-> vkCmdCopyImage (or vkCmdCopyImageToBuffer)
//   copyTarget stays COPY_DEST                   <-> copyTarget stays TRANSFER_DST_OPTIMAL
//   UAV barrier after Dispatch                   <-> compute-shader write -> fragment-shader read memory barrier
//   u0 UAV table (SRV/UAV heap index 1)          <-> set 0 binding 0 storage image (GENERAL layout)
//   b0 {uint width; uint height} (2 DWORDs)      <-> push constants 8 bytes, COMPUTE stage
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

class ResourceStatesResources {
public:
    static constexpr DXGI_FORMAT kOffscreenFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
    static constexpr UINT kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // Same 8 corners + colors as depth_test: the scene pass renders the same rotating cube.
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

    // 36 uint16 indices, every face CCW from outside (same as depth_test; FrontCounterClockwise TRUE).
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
        CreateDisplayRootSignature();
        CreateComputeRootSignature();
        CreateTexturesAndViews();
        CreateGeometry();
        CreateScenePipelineState();
        CreateDisplayPipelineState();
        CreateComputePipelineState();
        CreateCommandList();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_computePipelineState.Reset();
        m_displayPipelineState.Reset();
        m_scenePipelineState.Reset();
        m_computeRootSignature.Reset();
        m_displayRootSignature.Reset();
        m_sceneRootSignature.Reset();
        m_srvUavHeap.Reset();
        m_dsvHeap.Reset();
        m_rtvHeap.Reset();
        m_depthBuffer.Reset();
        m_copyTarget.Reset();
        m_offscreen.Reset();
        m_indexBuffer.Reset();
        m_vertexBuffer.Reset();
        m_csBytecode.clear();
        m_psDisplayBytecode.clear();
        m_vsDisplayBytecode.clear();
        m_psSceneBytecode.clear();
        m_vsSceneBytecode.clear();
        m_context = nullptr;
    }

    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    // --- scene pass: cube -> offscreen R8G8B8A8_UNORM render target + D32_FLOAT depth ---
    ID3D12RootSignature* SceneRootSignature() const { return m_sceneRootSignature.Get(); }
    ID3D12PipelineState* ScenePipelineState() const { return m_scenePipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE OffscreenRtvHandle() const {
        return m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE DepthDsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    ID3D12Resource* OffscreenTexture() const { return m_offscreen.Get(); }
    ID3D12Resource* CopyTargetTexture() const { return m_copyTarget.Get(); }
    ID3D12Resource* DepthBuffer() const { return m_depthBuffer.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

    // --- display pass 1 and final display: sample offscreen as t0 -> back buffer ---
    ID3D12RootSignature* DisplayRootSignature() const { return m_displayRootSignature.Get(); }
    ID3D12PipelineState* DisplayPipelineState() const { return m_displayPipelineState.Get(); }
    ID3D12DescriptorHeap* SrvUavHeap() const { return m_srvUavHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE OffscreenSrvTableHandle() const {
        return m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();
    }

    // --- compute pass: write offscreen through u0 as UNORDERED_ACCESS ---
    ID3D12RootSignature* ComputeRootSignature() const { return m_computeRootSignature.Get(); }
    ID3D12PipelineState* ComputePipelineState() const { return m_computePipelineState.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE OffscreenUavTableHandle() const {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<UINT64>(m_srvUavIncrement); // descriptor index 1
        return handle;
    }

private:
    D3D12_CPU_DESCRIPTOR_HANDLE SrvUavCpuHandle(UINT index) const {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * m_srvUavIncrement;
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
    // 1. Scene root signature: b0 = 16 DWORDs (64 bytes = one float4x4 mvp), VERTEX stage.
    // =======================================================================
    void CreateSceneRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in resource_states_scene.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 bytes = float4x4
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
    // 2. Display root signature: t0 SRV descriptor table (1) + static sampler s0 (POINT + CLAMP),
    //    both in the PIXEL stage.
    // =======================================================================
    void CreateDisplayRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1; // t0 only
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &srvRange;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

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
            IID_PPV_ARGS(&m_displayRootSignature)));
    }

    // =======================================================================
    // 3. Compute root signature: b0 = 2 DWORDs (width, height) + u0 UAV descriptor table (1).
    // =======================================================================
    void CreateComputeRootSignature() {
        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1; // u0 only
        uavRange.BaseShaderRegister = 0;
        uavRange.RegisterSpace = 0;
        uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0; // register(b0) in resource_states_compute.hlsl
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 2; // 2 * 4 = 8 bytes = uint width, uint height
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &uavRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 2;
        desc.pParameters = params;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_computeRootSignature)));
    }

    // =======================================================================
    // 4. Textures and views: offscreen (RT+UAV), copyTarget (COPY_DEST), depth (DSV)
    // =======================================================================
    void CreateTexturesAndViews() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC textureDesc{};
        textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        textureDesc.Width = width;
        textureDesc.Height = height;
        textureDesc.DepthOrArraySize = 1;
        textureDesc.MipLevels = 1;
        textureDesc.Format = kOffscreenFormat;
        textureDesc.SampleDesc = {1, 0};
        textureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        // --- offscreen: the resource that walks the full state cycle every frame ---
        // ALLOW_RENDER_TARGET for pass 1's RTV, ALLOW_UNORDERED_ACCESS for the compute ride-along.
        D3D12_RESOURCE_DESC offscreenDesc = textureDesc;
        offscreenDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        D3D12_CLEAR_VALUE offscreenClear{};
        offscreenClear.Format = kOffscreenFormat;
        std::memcpy(offscreenClear.Color, common::kClearColor, sizeof(offscreenClear.Color));

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &offscreenDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &offscreenClear,
            IID_PPV_ARGS(&m_offscreen)));

        // --- copyTarget: only ever a CopyTextureRegion destination, stays COPY_DEST ---
        D3D12_RESOURCE_DESC copyDesc = textureDesc;
        copyDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &copyDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&m_copyTarget)));

        // --- depth: DSV-only, stays DEPTH_WRITE for the whole run ---
        D3D12_RESOURCE_DESC depthDesc = textureDesc;
        depthDesc.Format = kDepthFormat;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = kDepthFormat;
        depthClear.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear,
            IID_PPV_ARGS(&m_depthBuffer)));

        // --- RTV heap: 1 CPU-only descriptor for the offscreen color target ---
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)));

        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = kOffscreenFormat;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(m_offscreen.Get(), &rtvDesc, OffscreenRtvHandle());

        // --- DSV heap: 1 CPU-only descriptor for the scene pass depth ---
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

        // --- SRV/UAV heap: 2 SHADER_VISIBLE descriptors: index 0 SRV, index 1 UAV ---
        D3D12_DESCRIPTOR_HEAP_DESC srvUavHeapDesc{};
        srvUavHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvUavHeapDesc.NumDescriptors = 2;
        srvUavHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvUavHeapDesc, IID_PPV_ARGS(&m_srvUavHeap)));
        m_srvUavIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = kOffscreenFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_offscreen.Get(), &srvDesc, SrvUavCpuHandle(0));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = kOffscreenFormat;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = 0;
        uavDesc.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(m_offscreen.Get(), nullptr, &uavDesc,
                                          SrvUavCpuHandle(1));

        LOG_INFO("[ResourceStates] offscreen %ux%u R8G8B8A8_UNORM (RT+UAV, initial RENDER_TARGET), copyTarget R8G8B8A8_UNORM (COPY_DEST), depth D32_FLOAT (DEPTH_WRITE); 1 RTV, 1 DSV, 2 SRV/UAV descriptors",
                 width, height);
    }

    // =======================================================================
    // 5. Cube geometry: 8 x VertexPC + 36 uint16 indices, same as depth_test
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
    // 6a. Scene PSO: cube -> offscreen R8G8B8A8_UNORM + D32_FLOAT depth
    // =======================================================================
    void CreateScenePipelineState() {
        m_vsSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.vs.cso");
        m_psSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.ps.cso");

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

        desc.BlendState.AlphaToCoverageEnable = FALSE;
        desc.BlendState.IndependentBlendEnable = FALSE;
        DisableBlend(desc.BlendState.RenderTarget[0]);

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

        HR(m_context->Device()->CreateGraphicsPipelineState(
            &desc, IID_PPV_ARGS(&m_scenePipelineState)));
    }

    // =======================================================================
    // 6b. Display PSO: fullscreen triangle -> back buffer (no depth, no cull)
    // =======================================================================
    void CreateDisplayPipelineState() {
        m_vsDisplayBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.vs.cso");
        m_psDisplayBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsDisplayBytecode.data(), m_vsDisplayBytecode.size()};
        desc.PS = {m_psDisplayBytecode.data(), m_psDisplayBytecode.size()};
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
        desc.pRootSignature = m_displayRootSignature.Get();

        HR(m_context->Device()->CreateGraphicsPipelineState(
            &desc, IID_PPV_ARGS(&m_displayPipelineState)));
    }

    // =======================================================================
    // 6c. Compute PSO: in-place tint of the offscreen RGBA8_UNORM texture through a UAV
    // =======================================================================
    void CreateComputePipelineState() {
        m_csBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_compute.cs.cso");

        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = m_computeRootSignature.Get();
        desc.CS = {m_csBytecode.data(), m_csBytecode.size()};
        desc.NodeMask = 0;
        desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

        HR(m_context->Device()->CreateComputePipelineState(
            &desc, IID_PPV_ARGS(&m_computePipelineState)));

        LOG_INFO("PSO created (scene -> offscreen R8G8B8A8_UNORM + D32_FLOAT depth; display -> back buffer, 1 SRV + POINT/CLAMP sampler; compute -> u0 UAV, 8x8 groups)");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_sceneRootSignature;
    ComPtr<ID3D12RootSignature> m_displayRootSignature;
    ComPtr<ID3D12RootSignature> m_computeRootSignature;
    ComPtr<ID3D12PipelineState> m_scenePipelineState;
    ComPtr<ID3D12PipelineState> m_displayPipelineState;
    ComPtr<ID3D12PipelineState> m_computePipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_offscreen;
    ComPtr<ID3D12Resource> m_copyTarget;
    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvUavHeap;
    UINT m_srvUavIncrement = 0;

    std::vector<std::uint8_t> m_vsSceneBytecode;
    std::vector<std::uint8_t> m_psSceneBytecode;
    std::vector<std::uint8_t> m_vsDisplayBytecode;
    std::vector<std::uint8_t> m_psDisplayBytecode;
    std::vector<std::uint8_t> m_csBytecode;
};

} // namespace demo