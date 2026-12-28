// ---------------------------------------------------------------------------
// [Compute Shader] D3D12 resources — creation and one-time setup
//
// Split from ComputeShaderDemo.h (same pattern as the previous demos): this file owns everything
// created once in Init():
//   1. Compute root signature:
//        param 0: b0 root constants, 4 DWORDs = 16 bytes (ComputeParams: time, width, height, pad)
//        param 1: descriptor table with one UAV (u0) for gOutput
//        flags  : NONE (compute pipelines do not use the input assembler)
//   2. Present root signature (same as render_to_texture): descriptor table with one SRV (t0)
//      + static sampler s0 (POINT + CLAMP); no constants. Reused by the present PSO, which is
//      built from the UNMODIFIED shaders/render_to_texture_present.hlsl (as required by T18).
//   3. UAV texture: R8G8B8A8_UNORM, context.Width() x context.Height(), DEFAULT heap,
//      ALLOW_UNORDERED_ACCESS, initial state UNORDERED_ACCESS, no clear value (every pixel is
//      overwritten by the dispatch each frame).
//      One descriptor heap (CBV_SRV_UAV, SHADER_VISIBLE, 2 entries) holds TWO views of the SAME
//      texture:
//        entry 0: UAV (u0) for the compute shader write
//        entry 1: SRV (t0) for the present pixel shader read
//   4. Compute PSO (compute_plasma.cs.cso).
//   5. Present PSO: uses render_to_texture_present.vs.cso / .ps.cso — the exact same compiled
//      fullscreen-triangle shader as render_to_texture's pass 2; empty input layout (SV_VertexID),
//      CULL NONE, depth OFF, DSVFormat UNKNOWN, RTV format = back-buffer format.
//
// Resource states across one frame:
//   UAV texture : UNORDERED_ACCESS -(dispatch writes)-> UNORDERED_ACCESS
//                 -(barrier)-> PIXEL_SHADER_RESOURCE (present PS samples it as SRV)
//                 -(barrier)-> UNORDERED_ACCESS (ready for next frame's dispatch)
//   back buffer : PRESENT -(barrier)-> RENDER_TARGET -(barrier)-> PRESENT
//
// D3D12 <-> Vulkan mapping for the compute-specific pieces:
//   compute root signature b0 16B root constants       <-> vkCmdPushConstants(16 bytes, VK_SHADER_STAGE_COMPUTE_BIT, 0)
//   UAV descriptor table (u0)                          <-> descriptor set 0 binding 0 (STORAGE_IMAGE, rgba8)
//   RWTexture2D<float4> gOutput                         <-> image2D with [[vk::image_format("rgba8")]] -> Rgba8
//   Dispatch(160, 90, 1) with [numthreads(8,8,1)]       <-> vkCmdDispatch(160, 90, 1)
//   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE barrier   <-> VK_IMAGE_LAYOUT_GENERAL / pipeline barrier
//                                                           (GENERAL -> SHADER_READ_ONLY_OPTIMAL)
//   present SRV (t0) + static sampler POINT/CLAMP       <-> descriptor set 0 binding 0 SAMPLED_IMAGE + binding 1 SAMPLER
//   DrawInstanced(3, 1, 0, 0)                           <-> vkCmdDraw(3, 1, 0, 0)
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class ComputeShaderResources {
public:
    // RGBA8_UNORM: same format as render_to_texture's offscreen target, so the unmodified present
    // shader works unchanged; stores clamp to [0,1] automatically. See compute_plasma.hlsl.
    static constexpr DXGI_FORMAT kTextureFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr UINT kThreadGroupSize = 8; // must match [numthreads(8, 8, 1)] in compute_plasma.hlsl

    // Must match ComputeParams in shaders/compute_plasma.hlsl (16 bytes, b0).
    struct ComputeParams {
        float time;
        float width;
        float height;
        float padding;
    };
    static_assert(sizeof(ComputeParams) == 16, "ComputeParams must be 16 bytes (4 root constants)");

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateComputeRootSignature();
        CreatePresentRootSignature();
        CreateUavTextureAndViews();
        CreatePipelineStates();
        CreateCommandList();
    }

    // Resets the demo command list for this frame slot. A reset command list forgets root
    // signatures, PSOs and descriptor heaps, so ComputeShaderDemo.h binds them per pass.
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_presentPipelineState.Reset();
        m_computePipelineState.Reset();
        m_presentRootSignature.Reset();
        m_computeRootSignature.Reset();
        m_descriptorHeap.Reset();
        m_texture.Reset();
        m_csBytecode.clear();
        m_vsPresentBytecode.clear();
        m_psPresentBytecode.clear();
        m_context = nullptr;
    }

    // --- compute pass ---
    ID3D12RootSignature* ComputeRootSignature() const { return m_computeRootSignature.Get(); }
    ID3D12PipelineState* ComputePipelineState() const { return m_computePipelineState.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE UavTableHandle() const { return m_uavGpuHandle; }
    ID3D12Resource* Texture() const { return m_texture.Get(); }
    // 160 x 90 x 1 for 1280x720 (rounded up so non-multiple-of-8 sizes still cover every texel).
    UINT DispatchGroupsX() const { return (m_context->Width() + kThreadGroupSize - 1) / kThreadGroupSize; }
    UINT DispatchGroupsY() const { return (m_context->Height() + kThreadGroupSize - 1) / kThreadGroupSize; }

    // --- present pass (reuses render_to_texture_present.hlsl) ---
    ID3D12RootSignature* PresentRootSignature() const { return m_presentRootSignature.Get(); }
    ID3D12PipelineState* PresentPipelineState() const { return m_presentPipelineState.Get(); }
    ID3D12DescriptorHeap* DescriptorHeap() const { return m_descriptorHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvTableHandle() const { return m_srvGpuHandle; }

private:
    // =======================================================================
    // 1a. Compute root signature:
    //     b0 root constants (4 DWORDs = 16 bytes) + u0 UAV descriptor table.
    //     No static samplers, no flags (compute pipelines never use input assembler state).
    // =======================================================================
    void CreateComputeRootSignature() {
        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0; // register(u0) in compute_plasma.hlsl
        uavRange.RegisterSpace = 0;
        uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0; // register(b0) ComputeParams
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 4; // 16 bytes: time, width, height, padding
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; // compute has no stage-specific enum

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
    // 1b. Present root signature: identical to render_to_texture's present pass —
    //     root parameter 0: descriptor table with one SRV (t0), PIXEL stage
    //     static sampler s0: POINT filtering + CLAMP addressing, PIXEL stage
    //     No constants: the present shader takes everything from SV_VertexID and the texture.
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
            IID_PPV_ARGS(&m_presentRootSignature)));
    }

    // =======================================================================
    // 2. UAV texture + UAV/SRV descriptors (one texture, two views in the same heap)
    //    The texture starts in UNORDERED_ACCESS (the state the compute pass writes in) and is
    //    deliberately not cleared: the 160x90 dispatch covers all 1280x720 pixels every frame.
    // =======================================================================
    void CreateUavTextureAndViews() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = kTextureFormat;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; // required for use as a UAV

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_texture)));

        // One shader-visible CBV/SRV/UAV heap with two descriptors over the same texture:
        //   [0] UAV (u0) — compute writes it
        //   [1] SRV (t0) — present reads it
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = 2;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_descriptorHeap)));

        const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = m_descriptorHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = m_descriptorHeap->GetGPUDescriptorHandleForHeapStart();

        D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = cpuStart;
        D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = cpuStart;
        srvCpu.ptr += increment;
        m_uavGpuHandle = gpuStart;
        m_srvGpuHandle = gpuStart;
        m_srvGpuHandle.ptr += increment;

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = kTextureFormat;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = 0;
        uavDesc.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(m_texture.Get(), nullptr, &uavDesc, uavCpu);

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = kTextureFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_texture.Get(), &srvDesc, srvCpu);

        LOG_INFO("[Compute] UAV %ux%u R8G8B8A8_UNORM (DEFAULT heap, initial UNORDERED_ACCESS) ready: descriptor u0 (UAV) + descriptor t0 (SRV); dispatch %ux%ux1 groups of %ux%u threads; present reuses render_to_texture_present.hlsl with POINT+CLAMP",
                 width, height, DispatchGroupsX(), DispatchGroupsY(), kThreadGroupSize, kThreadGroupSize);
    }

    // =======================================================================
    // 3. Compute PSO + present PSO
    //    Compute PSO: only a CS blob + the compute root signature (no rasterizer/blend/depth state).
    //    Present PSO: identical to render_to_texture's present pass — it loads the SAME compiled
    //    render_to_texture_present.vs.cso / .ps.cso files, proving the shader is reused unchanged.
    // =======================================================================
    void CreatePipelineStates() {
        m_csBytecode = common::LoadBinaryFile(SHADER_DIR "/compute_plasma.cs.cso");
        m_vsPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.cso");
        m_psPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.cso");

        // -------- compute PSO --------
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = m_computeRootSignature.Get();
            desc.CS = {m_csBytecode.data(), m_csBytecode.size()};
            desc.NodeMask = 0;
            desc.CachedPSO = {nullptr, 0};
            desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
            HR(m_context->Device()->CreateComputePipelineState(&desc, IID_PPV_ARGS(&m_computePipelineState)));
        }

        // -------- present PSO (fullscreen triangle sampling the UAV texture as SRV) --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsPresentBytecode.data(), m_vsPresentBytecode.size()};
            desc.PS = {m_psPresentBytecode.data(), m_psPresentBytecode.size()};
            // Empty input layout: the present VS builds the fullscreen triangle from SV_VertexID.
            desc.InputLayout = {nullptr, 0};
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

            desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // fullscreen triangle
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

            // Present pass: no depth test, no depth attachment (fullscreen triangle covers every
            // pixel once and just copies the sampled texel color).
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
            desc.pRootSignature = m_presentRootSignature.Get();

            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_presentPipelineState)));
        }

        LOG_INFO("PSOs created (compute: compute_plasma.cs %zu bytes + b0 16B + u0 UAV table; present: reused render_to_texture_present VS %zu B / PS %zu B, CULL NONE, depth off)",
                 m_csBytecode.size(), m_vsPresentBytecode.size(), m_psPresentBytecode.size());
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_computeRootSignature;
    ComPtr<ID3D12RootSignature> m_presentRootSignature;
    ComPtr<ID3D12PipelineState> m_computePipelineState;
    ComPtr<ID3D12PipelineState> m_presentPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_texture;
    ComPtr<ID3D12DescriptorHeap> m_descriptorHeap;
    D3D12_GPU_DESCRIPTOR_HANDLE m_uavGpuHandle{};
    D3D12_GPU_DESCRIPTOR_HANDLE m_srvGpuHandle{};

    std::vector<std::uint8_t> m_csBytecode;
    std::vector<std::uint8_t> m_vsPresentBytecode;
    std::vector<std::uint8_t> m_psPresentBytecode;
};

} // namespace demo