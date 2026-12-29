// ---------------------------------------------------------------------------
// [GPU Timing] D3D12 资源 —— 创建与一次性初始化
//
// 本示例用硬件 TIMESTAMP 查询测量 GPU 时间。场景故意保持很小
//（depth_test 的旋转立方体，复用 depth_test 着色器），这样示例的重点
// 是计时机制而不是像素：
//
//   1. 查询堆 : D3D12_QUERY_HEAP_TYPE_TIMESTAMP 堆，每帧 2 个查询
//                   [0] = 帧开始，[1] = 帧结束。由 CreateQueryHeap() 创建。
//   2. 标记   : cmdList->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, index) —— 当命令
//                   在命令列表中执行到这个位置时，GPU 把它的 64 位时间戳计数器
//                   写进查询。index 0 在帧的最开头记录，index 1 在最后一次绘制 /
//                   barrier 之后记录。
//   3. 解析   : ResolveQueryData(heap, TIMESTAMP, 0, 2, readbackBuffer, 0) 把两个
//                   64 位值拷进一个 READBACK 堆缓冲（创建时为 COPY_DEST 状态，
//                   这是 ResolveQueryData 唯一接受的目标状态；之后不再改变）。
//                   ResolveQueryData 还会重置被解析的查询，所以下一帧可以再次记录
//                   索引 0/1（D3D12 没有单独的 ResetQueryHeap 调用）。
//   4. 同步   : Context::EndFrame() 提交 + 呈现之后，Context::WaitForGpu()
//                   在队列 fence 上阻塞，直到解析真正执行完；只有这时对回读缓冲的
//                   Map() 才保证能看到这些值。
//   5. 换算   : ms = (timestampEnd - timestampBegin) * 1000.0 / timestampFrequency，其中
//                   timestampFrequency 来自 queue->GetTimestampFrequency()（每秒 tick 数
//                   —— 依赖硬件，比如 AMD 上是 100000000，即每 tick 10 ns）。
//
// D3D12 <-> Vulkan 映射（Vulkan 孪生实现在 source/gpu_timing/vulkan/）：
//   D3D12_QUERY_HEAP_TYPE_TIMESTAMP + EndQuery(TIMESTAMP, i)
//                                       <-> VkQueryPool(VK_QUERY_TYPE_TIMESTAMP) + vkCmdWriteTimestamp
//   ResolveQueryData(heap, TIMESTAMP, first, count, readbackBuffer, offset)
//                                       <-> vkCmdCopyQueryPoolResults(..., VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
//   回读缓冲（HEAP_TYPE_READBACK、COPY_DEST）+ Map/Unmap
//                                       <-> VkBuffer（HOST_VISIBLE | HOST_COHERENT、TRANSFER_DST）+ map
//   WaitForGpu()（队列 fence）          <-> vkQueueSubmit + vkWaitForFences
//   queue->GetTimestampFrequency()      <-> VkPhysicalDeviceProperties::limits.timestampPeriod（每 tick 纳秒数）
//   （无需查询重置调用）                <-> 命令缓冲开头的 vkCmdResetQueryPool
//
// 渲染部分是完全未修改的 depth_test 立方体：相同的 8 顶点 / 36 索引（common::VertexPC），
// 相同的 mvp（P = Perspective(0.9, aspect, 0.1, 100)，V = LookAt({2.6,2.0,3.4} -> 原点)，
// W = RotateY(t*0.8) * RotateX(t*0.48)），相同的 PSO（背面剔除 BACK、正面 CCW、深度 LESS + 写 ALL、
// D32_FLOAT），相同的 64 字节 b0 {mvp}。共享着色器是 shaders/depth_test.hlsl（CMake 目标
// 使用 REUSE_SHADER_SET depth_test），所以本 demo 不编译自己的 HLSL。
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
    // 时间戳堆里的查询索引：每帧一对，每帧解析（从而重置），
    // 供下一帧再次记录。
    static constexpr UINT kQueryFrameBegin = 0;
    static constexpr UINT kQueryFrameEnd = 1;
    static constexpr UINT kQueryCount = 2;

    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // 与 depth_test 相同
    static constexpr UINT kCubeIndexCount = 36;

    // depth_test 的立方体：[-1, 1]^3 里的 8 个角点，颜色由角点位置推导
    //（x -> 红，y -> 绿，z -> 蓝，保持在 [0.25, 1.0]，避免角点在黑色背景上消失）。
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0：后-下-左
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1：后-下-右
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2：后-上-右
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3：后-上-左
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4：前-下-左
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5：前-下-右
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6：前-上-右
        {{-1.0f,  1.0f,  1.00f}, {0.25f, 1.00f, 1.00f}}, // 7：前-上-左
    };

    // 36 个 uint16 索引，每个面从外侧看都是 CCW（与 depth_test 相同）。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z 面
        1, 0, 3, 1, 3, 2, // -Z 面
        1, 2, 6, 1, 6, 5, // +X 面
        0, 4, 7, 0, 7, 3, // -X 面
        3, 7, 6, 3, 6, 2, // +Y 面
        0, 1, 5, 0, 5, 4, // -Y 面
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

    // 为当前帧槽位重置 demo 命令列表（PSO 重置为 null，让调用方
    // 设置它需要的每一份状态，与其它多状态 demo 的模式相同）。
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

    // --- 与 demo 共享 ---
    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* PipelineState() const { return m_pipelineState.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }
    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    std::uint64_t TimestampFrequency() const { return m_timestampFrequency; }

    // ---- 时间戳查询录制（五步顺序见文件头） ----

    // 帧开始：命令列表执行到这里时，GPU 写入 timestamp[kQueryFrameBegin]。
    // 必须是本帧的第一条命令，这样测量范围才覆盖整个 pass。
    void RecordFrameBegin(ID3D12GraphicsCommandList* cmdList) {
        cmdList->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kQueryFrameBegin);
    }

    // 帧结束 + 解析：记录 timestamp[kQueryFrameEnd]，然后把两个 64 位值拷进
    // 回读缓冲。ResolveQueryData 要求目标是处于 D3D12_RESOURCE_STATE_COPY_DEST 的
    // READBACK 堆缓冲（创建时就是该状态，之后不再离开），并且目标偏移
    // 8 字节对齐（0 满足）。解析还会重置这两个查询，使下一帧可以再次
    // 记录它们。
    void RecordFrameEndAndResolve(ID3D12GraphicsCommandList* cmdList) {
        cmdList->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kQueryFrameEnd);
        cmdList->ResolveQueryData(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                  kQueryFrameBegin, kQueryCount, m_queryReadback.Get(), 0);
    }

    // 读取两个已解析的时间戳并换算为毫秒。
    // 前提条件：GPU 必须已经执行完命令列表（Context::WaitForGpu()），否则
    // 回读缓冲里仍是陈旧 / 未定义的数据。
    // ms = (end - begin) / frequency * 1000，frequency = GPU 每秒时间戳 tick 数。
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

    // 根签名：b0 根常量装 mvp（64 字节 = 16 个 DWORD），VERTEX 可见 ——
    // 与 depth_test 根签名完全相同，因为逐字复用 depth_test 着色器。
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // depth_test.hlsl 中的 register(b0)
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

    // D32_FLOAT 深度目标用于立方体 pass，创建时为 DEPTH_WRITE 且从不转换状态
    //（它只用作 DSV）。与 depth_test 完全相同。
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

    // 与 depth_test 相同的 PSO，加载 depth_test 着色器二进制（REUSE_SHADER_SET depth_test）。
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
    // 时间戳查询堆 + 回读缓冲 + tick 频率。
    //   query heap     : D3D12_QUERY_HEAP_TYPE_TIMESTAMP，kQueryCount = 2 个槽位
    //   readback buffer: HEAP_TYPE_READBACK（CPU 可见、GPU 所有），2 x uint64 = 16 字节，
    //                    创建时为 COPY_DEST —— ResolveQueryData 要求的目态；
    //                    回读缓冲不需要切换到其它状态。
    //   frequency      : queue->GetTimestampFrequency() = GPU 每秒时间戳 tick 数。
    //                    （Vulkan 里 frequency 的等价物 = 1e9 / limits.timestampPeriod。）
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