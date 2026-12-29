// ---------------------------------------------------------------------------
// [GPU Timing] D3D12 resources — creation and one-time setup
//
// This example measures GPU time with hardware TIMESTAMP queries. The scene stays
// deliberately tiny (the depth_test rotating cube, reusing the depth_test shaders) so the
// example is about the timing mechanism, not about pixels:
//
//   1. Query heap : D3D12_QUERY_HEAP_TYPE_TIMESTAMP heap with 2 queries per frame
//                   [0] = frame begin, [1] = frame end. Created by CreateQueryHeap().
//   2. Markers    : cmdList->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, index) — the GPU
//                   writes its 64-bit timestamp counter into the query when the command
//                   reaches that point in the command list. index 0 is recorded at the very
//                   top of the frame, index 1 after the last draw / barrier.
//   3. Resolve    : ResolveQueryData(heap, TIMESTAMP, 0, 2, readbackBuffer, 0) copies both
//                   64-bit values into a READBACK-heap buffer (created in COPY_DEST state,
//                   the only state ResolveQueryData accepts as destination; it never changes).
//                   ResolveQueryData also resets the resolved queries, so indices 0/1 can be
//                   recorded again next frame (D3D12 has no separate ResetQueryHeap call).
//   4. Sync       : after Context::EndFrame() submits + presents, Context::WaitForGpu()
//                   blocks on the queue fence until the resolve has actually executed;
//                   only then is Map() on the readback buffer guaranteed to see the values.
//   5. Convert    : ms = (timestampEnd - timestampBegin) * 1000.0 / timestampFrequency, where
//                   timestampFrequency comes from queue->GetTimestampFrequency() (ticks per
//                   second — hardware dependent, e.g. 100000000 on AMD = 10 ns per tick).
//
// D3D12 <-> Vulkan mapping (the Vulkan twin lives in source/gpu_timing/vulkan/):
//   D3D12_QUERY_HEAP_TYPE_TIMESTAMP + EndQuery(TIMESTAMP, i)
//                                       <-> VkQueryPool(VK_QUERY_TYPE_TIMESTAMP) + vkCmdWriteTimestamp
//   ResolveQueryData(heap, TIMESTAMP, first, count, readbackBuffer, offset)
//                                       <-> vkCmdCopyQueryPoolResults(..., VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
//   readback buffer (HEAP_TYPE_READBACK, COPY_DEST) + Map/Unmap
//                                       <-> VkBuffer (HOST_VISIBLE | HOST_COHERENT, TRANSFER_DST) + map
//   WaitForGpu() (queue fence)          <-> vkQueueSubmit + vkWaitForFences
//   queue->GetTimestampFrequency()      <-> VkPhysicalDeviceProperties::limits.timestampPeriod (ns per tick)
//   (no query reset call needed)        <-> vkCmdResetQueryPool at the start of the command buffer
//
// The render half is the depth_test cube unchanged: same 8 vertices / 36 indices (common::VertexPC),
// same mvp (P = Perspective(0.9, aspect, 0.1, 100), V = LookAt({2.6,2.0,3.4} -> origin),
// W = RotateY(t*0.8) * RotateX(t*0.48)), same PSO (cull BACK, front CCW, depth LESS + write ALL,
// D32_FLOAT), same 64-byte b0 {mvp}. The shared shaders are shaders/depth_test.hlsl (the CMake target
// uses REUSE_SHADER_SET depth_test), so this demo compiles no HLSL of its own.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <cstring>
#include <stdexcept>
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

class GpuTimingResources {
public:
    // Query indices inside the timestamp heap: one pair per frame, resolved (and thereby reset)
    // every frame before the next frame records into them again.
    static constexpr UINT kQueryFrameBegin = 0;
    static constexpr UINT kQueryFrameEnd = 1;
    static constexpr UINT kQueryCount = 2;

    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // same as depth_test
    static constexpr UINT kCubeIndexCount = 36;

    // depth_test's cube: 8 corners in [-1, 1]^3, color derived from the corner position
    // (x -> red, y -> green, z -> blue, kept in [0.25, 1.0] so no corner vanishes on black).
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.00f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 uint16 indices, every face CCW seen from outside (identical to depth_test).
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
        CreateRootSignature();
        CreateDepthBuffer();
        CreateBuffers();
        CreatePipelineState();
        CreateTimestampQueries();
        CreateCommandList();
    }

    // Resets the demo command list for this frame slot (the PSO is reset to null so the caller
    // sets every piece of state it needs, the same pattern as the other multi-state demos).
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_rootSignature.Reset();
        m_vertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_depthBuffer.Reset();
        m_dsvHeap.Reset();
        m_queryHeap.Reset();
        m_queryReadback.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_context = nullptr;
    }

    // --- shared with the demo ---
    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* PipelineState() const { return m_pipelineState.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }
    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    std::uint64_t TimestampFrequency() const { return m_timestampFrequency; }

    // ---- timestamp query recording (see the file header for the 5-step sequence) ----

    // Frame start: GPU writes timestamp[kQueryFrameBegin] when the command list reaches here.
    // Must be the first command of the frame so the measured range covers the whole pass.
    void RecordFrameBegin(ID3D12GraphicsCommandList* cmdList) {
        cmdList->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kQueryFrameBegin);
    }

    // Frame end + resolve: records timestamp[kQueryFrameEnd], then copies both 64-bit values into
    // the readback buffer. ResolveQueryData requires the destination to be a READBACK-heap buffer
    // in D3D12_RESOURCE_STATE_COPY_DEST (it was created in that state and never leaves it) and an
    // 8-byte aligned destination offset (0 is). Resolving also resets the two queries so the next
    // frame can record into them again.
    void RecordFrameEndAndResolve(ID3D12GraphicsCommandList* cmdList) {
        cmdList->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kQueryFrameEnd);
        cmdList->ResolveQueryData(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                  kQueryFrameBegin, kQueryCount, m_queryReadback.Get(), 0);
    }

    // Reads the two resolved timestamps and converts to milliseconds.
    // PRECONDITION: the GPU must have finished the command list (Context::WaitForGpu()), otherwise
    // the readback buffer still holds stale / undefined data.
    // ms = (end - begin) / frequency * 1000, where frequency = GPU timestamp ticks per second.
    double ReadFrameMilliseconds() {
        void* mapped = nullptr;
        HR(m_queryReadback->Map(0, nullptr, &mapped));
        const auto* timestamps = static_cast<const std::uint64_t*>(mapped);
        const std::uint64_t begin = timestamps[kQueryFrameBegin];
        const std::uint64_t end = timestamps[kQueryFrameEnd];
        m_queryReadback->Unmap(0, nullptr);
        return static_cast<double>(end - begin) * 1000.0 /
               static_cast<double>(m_timestampFrequency);
    }

private:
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

    // Root signature: b0 root constants with mvp (64 bytes = 16 DWORDs), VERTEX visibility —
    // exactly the depth_test root signature, because the depth_test shaders are reused verbatim.
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in depth_test.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 64 bytes = sizeof(float4x4)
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
            IID_PPV_ARGS(&m_rootSignature)));
    }

    // D32_FLOAT depth target for the cube pass, created in DEPTH_WRITE and never transitioned
    // (it is only ever used as a DSV). Identical to depth_test.
    void CreateDepthBuffer() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = m_context->Width();
        depthDesc.Height = m_context->Height();
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kDepthFormat;
        clearValue.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clearValue, IID_PPV_ARGS(&m_depthBuffer)));

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        heapDesc.NumDescriptors = 1;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc,
                                       m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
    }

    void CreateBuffers() {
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

    // Same PSO as depth_test, loading the depth_test shader binaries (REUSE_SHADER_SET depth_test).
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};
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
        desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
        desc.DSVFormat = kDepthFormat;
        desc.pRootSignature = m_rootSignature.Get();
        HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
    }

    // =======================================================================
    // Timestamp query heap + readback buffer + tick frequency.
    //   query heap     : D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kQueryCount = 2 slots
    //   readback buffer: HEAP_TYPE_READBACK (CPU-visible, GPU-owned), 2 x uint64 = 16 bytes,
    //                    created in COPY_DEST — the required destination state for
    //                    ResolveQueryData; a readback buffer never needs another state.
    //   frequency      : queue->GetTimestampFrequency() = GPU timestamp ticks per second.
    //                    (Vulkan equivalent of frequency = 1e9 / limits.timestampPeriod.)
    // =======================================================================
    void CreateTimestampQueries() {
        ID3D12Device* device = m_context->Device();

        D3D12_QUERY_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        heapDesc.Count = kQueryCount;
        heapDesc.NodeMask = 0;
        HR(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_queryHeap)));

        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC readbackDesc{};
        readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        readbackDesc.Width = static_cast<std::uint64_t>(kQueryCount) * sizeof(std::uint64_t);
        readbackDesc.Height = 1;
        readbackDesc.DepthOrArraySize = 1;
        readbackDesc.MipLevels = 1;
        readbackDesc.Format = DXGI_FORMAT_UNKNOWN;
        readbackDesc.SampleDesc = {1, 0};
        readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HR(device->CreateCommittedResource(
            &readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_queryReadback)));

        HR(m_context->Queue()->GetTimestampFrequency(&m_timestampFrequency));
        if (m_timestampFrequency == 0) {
            throw std::runtime_error("[gpu_timing] GetTimestampFrequency returned 0 ticks/s");
        }
        LOG_INFO("[gpu_timing] timestamp query heap ready: %u queries (begin=%u, end=%u), "
                 "readback buffer %zu bytes, timestamp frequency=%llu ticks/s",
                 kQueryCount, kQueryFrameBegin, kQueryFrameEnd,
                 static_cast<std::size_t>(kQueryCount * sizeof(std::uint64_t)),
                 static_cast<unsigned long long>(m_timestampFrequency));
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_pipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    ComPtr<ID3D12QueryHeap> m_queryHeap;
    ComPtr<ID3D12Resource> m_queryReadback;
    std::uint64_t m_timestampFrequency = 0;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo