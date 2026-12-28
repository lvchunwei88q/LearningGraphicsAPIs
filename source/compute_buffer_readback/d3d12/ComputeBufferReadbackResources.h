// ---------------------------------------------------------------------------
// [Compute Buffer Readback] D3D12 资源 —— 缓冲、描述符、PSO、一次性验证
//
// 本 demo 关注 GPU -> CPU 往返，而不是画面：
//   1. CPU 在 UPLOAD 堆中填充一个确定性的 StructuredBuffer<float4> 输入（1024 个元素，每个 16 字节，
//      共 16384 字节）。
//   2. 计算着色器 compute_readback.hlsl（cs_6_0，[numthreads(64,1,1)]，Dispatch(2,1,1)）：
//      每个线程处理 8 个元素；out = in * 2.0 + float4(1, 2, 3, 4)。
//      结果写入位于 DEFAULT 堆 UAV 缓冲中的 RWStructuredBuffer<float4>。
//   3. 用 CopyBufferRegion 把 UAV 缓冲拷贝进 READBACK 堆缓冲，fence 发信号并等待，
//      之后 CPU 才 Map() / memcpy / Unmap() 它。
//   4. 1024 个元素逐一与 common::ComputeReadbackExpected() 的 CPU 参考比较，容差 0。
//   5. 每帧一个很小的全屏三角形 PSO（compute_readback_present.hlsl）通过第二个 SRV 描述符
//      读取同一个输出缓冲，画出 32x32 色块，使 --screenshot / --self-test 有真实像素。
//      数值验证从不读取 swap chain；它只读计算输出的字节。
//
// 堆的选择（初学者容易做错的部分）：
//   * DEFAULT 堆（VRAM）：GPU 访问 UAV 快（输出缓冲），但 CPU 不能 Map() 它。
//     ID3D12Resource::Map 只对 UPLOAD 和 READBACK 堆有效。
//   * UPLOAD 堆（系统内存，CPU 写/GPU 读）：输入缓冲。以
//     D3D12_RESOURCE_STATE_GENERIC_READ 创建，可立即作为 SRV 读取。
//   * READBACK 堆（系统内存，GPU 写/CPU 读）：拷贝目标。以
//     D3D12_RESOURCE_STATE_COPY_DEST 创建；GPU 拷贝写入它，CPU 只读取它。
//
// 缓冲描述符（一个共享 CBV_SRV_UAV 堆，3 个条目）：
//   [0] input  SRV (t0)  —— 结构步长 16，1024 个元素
//   [1] output UAV (u0)  —— 结构步长 16，1024 个元素
//   [2] output SRV (t0)  —— 同一个输出缓冲，供 present PS 只读
//
// Root signature：
//   COMPUTE：
//     param 0：b0 root constants，4 个 DWORD = 16 字节（ReadbackParams：elementCount、
//              elementsPerThread、breakLastElement、padding）
//     param 1：描述符表，一个 SRV (t0) -> 输入缓冲
//     param 2：描述符表，一个 UAV (u0) -> 输出缓冲
//     flags：NONE（compute 不使用输入装配器，也没有采样器）
//   PRESENT：
//     param 0：描述符表，一个 SRV (t0) -> 输出缓冲（条目 [2]）
//     flags：ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT（没有顶点缓冲，但 PSO 是图形 PSO）；
//            无静态采样器（StructuredBuffer 读取不需要采样器）
//
// 一次性验证命令顺序（RunValidation）：
//   Dispatch(2,1,1) 写入输出 UAV
//     -> （Dispatch 之前：显式转换输出 COMMON -> UNORDERED_ACCESS；缓冲在
//        CreateCommittedResource 中的初始状态会被忽略，缓冲实际上处于 COMMON，
//        所以如果创建时传 UNORDERED_ACCESS 调试层会警告）
//     -> 对输出加 UAV barrier（D3D12_RESOURCE_BARRIER_TYPE_UAV）：在任何其他屏障或拷贝
//        发出之前，使 UAV 写入对后续读取者/拷贝可见
//     -> 转换输出：UNORDERED_ACCESS -> COPY_SOURCE
//     -> CopyBufferRegion(readback, 0, output, 0, 16384)
//     -> 转换输出：COPY_SOURCE -> PIXEL_SHADER_RESOURCE（为 present SRV 准备好；
//        由于计算 pass 只运行一次，它在剩余 demo 中保持该状态）
//     -> Close + ExecuteCommandLists；队列 Signal(fence, value)
//     -> CPU 在 Map() 之前等待 fence 事件（不是在拷贝入队之前等待：等待必须
//        发生在 GPU 完成信号上，否则 Map() 可能读到陈旧字节）
//     -> Map(readRange=[0, 16384]) / memcpy / Unmap(writtenRange=[0, 0])（CPU 只读）
//     -> 比较 1024 x 4 个 float 与 CPU 参考。
//
// D3D12 <-> Vulkan 映射（Vulkan 实现待定；相同着色器布局）：
//   STRUCTURED_BUFFER 输入 SRV (t0)              <-> 存储缓冲（只读），set 0 binding 0
//   STRUCTURED_BUFFER 输出 UAV (u0)              <-> 存储缓冲（读写），set 0 binding 1
//   b0 root constants 16 B                       <-> vkCmdPushConstants(16 B, COMPUTE)
//   Dispatch(2, 1, 1) 配合 [numthreads(64,1,1)]  <-> vkCmdDispatch(2, 1, 1)
//   UAV barrier + UNORDERED_ACCESS->COPY_SOURCE  <-> COMPUTE_SHADER|TRANSFER 着色器写入/读取
//                                                    内存屏障 + 缓冲 usage/队列同步
//   CopyBufferRegion 到 READBACK 堆              <-> vkCmdCopyBuffer 到 host-visible/coherent 缓冲
//   Map() 前等待 fence                           <-> 映射前 vkWaitForFences（或队列空闲）
//   present PS 中的输出 SRV (t0)                 <-> fragment 阶段中的存储缓冲（只读）
// ---------------------------------------------------------------------------
//   output SRV (t0) in present PS                 <-> storage buffer (read-only) in fragment stage
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "D3D12Context.h"
#include "DemoAssets.h"
#include "Log.h"
#include "ShaderIO.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class ComputeBufferReadbackResources {
public:
    // 必须与 shaders/compute_readback.hlsl 和 common/DemoAssets.h 一致。
    static constexpr UINT kElementCount = common::kComputeReadbackElementCount;         // 1024
    static constexpr UINT kElementsPerThread = common::kComputeReadbackElementsPerThread; // 8
    static constexpr UINT kThreadGroupSize = common::kComputeReadbackThreadGroupSize;   // 64
    static constexpr UINT kElementStride = common::kComputeReadbackElementStride;       // 16 bytes
    static constexpr UINT kBufferBytes = kElementCount * kElementStride;                // 16384 bytes
    // ceil(1024 / (64 * 8)) = 2 组；着色器对其他尺寸用 index < elementCount 保护。
    static constexpr UINT kDispatchGroups = (kElementCount + kThreadGroupSize * kElementsPerThread - 1) /
                                            (kThreadGroupSize * kElementsPerThread);

    // 必须与 shaders/compute_readback.hlsl 中的 ReadbackParams 一致：4 个 DWORD = 16 字节（b0 root constants）。
    struct ReadbackParams {
        UINT elementCount;       // 1024
        UINT elementsPerThread;  // 8
        UINT breakLastElement;   // 0 = correct; 1 = deliberate last-element X fault (--expect-failure)
        UINT padding;            // 0; keeps the block at 16 bytes
    };
    static_assert(sizeof(ReadbackParams) == 16, "ReadbackParams must be 16 bytes (4 root constants)");

    void Init(d3d12::Context& context) {
        m_context = &context;
        m_inputData = common::GenerateComputeReadbackInput();
        CreateBuffersAndViews();
        CreateRootSignatures();
        CreatePipelineStates();
        CreateCommandList();
        CreateSyncObjects();
    }

    // 只运行一次计算 pass，把输出缓冲拷贝进 READBACK 缓冲，等待 GPU 上拷贝完成，
    // 映射回读内存，把每个 float 与 CPU 参考比较（容差 0），并记录结果。
    // expectFailure 注入着色器故意设置的最后一个元素错误，并期望比较捕获它
    // （进程随后以非零退出：负向对照绝不能看起来像 PASS）。
    // non-zero: the negative control must NOT look like a PASS).
    void RunValidation(bool expectFailure) {
        if (m_validated) {
            return;
        }
        m_validated = true;
        m_expectFailure = expectFailure;

        ID3D12Device* device = m_context->Device();
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> cmdList;
        HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&cmdList)));

        // ---- 录制一次性计算 + 拷贝命令列表 ----
        ID3D12DescriptorHeap* heaps[] = {m_descriptorHeap.Get()};
        cmdList->SetDescriptorHeaps(1, heaps);

        ReadbackParams params{};
        params.elementCount = kElementCount;
        params.elementsPerThread = kElementsPerThread;
        params.breakLastElement = expectFailure ? 1u : 0u;
        params.padding = 0u;

        cmdList->SetComputeRootSignature(m_computeRootSignature.Get());
        cmdList->SetPipelineState(m_computePipelineState.Get());
        // b0：4 个 DWORD = 16 字节（elementCount、elementsPerThread、breakLastElement、padding）。
        cmdList->SetComputeRoot32BitConstants(0, 4, &params, 0);
        // Root 参数 1：输入 SRV 描述符表（t0）-> 描述符堆条目 [0]。
        cmdList->SetComputeRootDescriptorTable(1, m_inputSrvGpu);
        // Root 参数 2：输出 UAV 描述符表（u0）-> 描述符堆条目 [1]。
        cmdList->SetComputeRootDescriptorTable(2, m_outputUavGpu);

        // 输出缓冲以 COMMON 创建（见 CreateBuffersAndViews：D3D12 忽略 BUFFER 资源的
        // InitialState，创建时传 UNORDERED_ACCESS 调试层会警告）。在 Dispatch 通过 UAV
        // 写入它之前，显式声明转换到 UNORDERED_ACCESS；匹配的转换到 COPY_SOURCE 在下方
        // UAV barrier 之后执行，因此状态序列是 COMMON -> UNORDERED_ACCESS -> COPY_SOURCE。
        // UAV barrier below, so the state sequence is COMMON -> UNORDERED_ACCESS -> COPY_SOURCE.
        D3D12_RESOURCE_BARRIER outputToUav{};
        outputToUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        outputToUav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        outputToUav.Transition.pResource = m_output.Get();
        outputToUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        outputToUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        outputToUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cmdList->ResourceBarrier(1, &outputToUav);

        // 每组 64x1x1 线程，每线程 8 个元素 -> 2 组 x 64 线程 x 8 = 1024。
        cmdList->Dispatch(kDispatchGroups, 1, 1);

        LOG_INFO("[ComputeReadback] Dispatch(%u, 1, 1) with [numthreads(%u, 1, 1)] x %u elements/thread = %u elements; breakLastElement=%u",
                 kDispatchGroups, kThreadGroupSize, kElementsPerThread,
                 kDispatchGroups * kThreadGroupSize * kElementsPerThread, params.breakLastElement);

        // UAV barrier：计算着色器刚通过 UAV 写入 m_output。在其他单元（这里是拷贝引擎
        // 以 COPY_SOURCE 状态读取它）消费这些写入之前，UAV barrier 会排序无序访问写入并使它们
        // 可见。没有它，拷贝可能观察到部分写入/陈旧数据（调试层也可以标记该冒险）。
        // 这与下方的状态转换不同：barrier 排序 UAV 写入，转换改变资源状态使
        // CopyBufferRegion 合法。
        // writes, the transition changes the resource state so CopyBufferRegion is legal.
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = m_output.Get();
        cmdList->ResourceBarrier(1, &uavBarrier);

        // CopyBufferRegion 要求源缓冲处于 COPY_SOURCE 状态（dispatch 之后它当前是
        // UNORDERED_ACCESS）。目标 READBACK 缓冲以 COPY_DEST 创建，且从不离开该状态。
        // COPY_DEST and never leaves that state.
        D3D12_RESOURCE_BARRIER toCopySource{};
        toCopySource.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopySource.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        toCopySource.Transition.pResource = m_output.Get();
        toCopySource.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopySource.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        toCopySource.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmdList->ResourceBarrier(1, &toCopySource);

        // GPU 侧把整个 16384 字节结果拷贝进 READBACK 堆。没有 CPU 参与，
        // 也没有 Map：这里只在命令列表上记录拷贝。
        cmdList->CopyBufferRegion(m_readback.Get(), 0, m_output.Get(), 0, kBufferBytes);

        // 计算 pass 只运行一次；之后同一个输出缓冲每帧被 present 像素着色器通过 SRV 读取，
        // 这要求 PIXEL_SHADER_RESOURCE 状态。让它永久留在该状态（如果下次重跑验证需要
        // 再转换回去）。
        D3D12_RESOURCE_BARRIER toPresentSrv{};
        toPresentSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toPresentSrv.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        toPresentSrv.Transition.pResource = m_output.Get();
        toPresentSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toPresentSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toPresentSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmdList->ResourceBarrier(1, &toPresentSrv);

        HR(cmdList->Close());
        ID3D12CommandList* lists[] = {cmdList.Get()};
        m_context->Queue()->ExecuteCommandLists(1, lists);

        // Fence：Signal(value) 在命令列表之后入队，因此只有 Dispatch + UAV barrier +
        // CopyBufferRegion 在 GPU 上完成后，fence 才达到 value。CPU 必须在 Map() 之前
        // 等待该信号；更早映射会与 GPU 拷贝竞争，读到系统内存里碰巧存在的内容
        // （通常是零或陈旧字节）。
        const UINT64 fenceValue = ++m_fenceValue;
        HR(m_context->Queue()->Signal(m_fence.Get(), fenceValue));
        if (m_fence->GetCompletedValue() < fenceValue) {
            // 在检查/完成之前通过 SetEventOnCompletion 注册等待；对于
            // 自动重置事件，检查与等待之间的信号会被内核记住，
            // 并立即唤醒 WaitForSingleObject。
            HR(m_fence->SetEventOnCompletion(fenceValue, m_fenceEvent));
            const DWORD waitResult = WaitForSingleObject(m_fenceEvent, INFINITE);
            if (waitResult != WAIT_OBJECT_0) {
                throw std::runtime_error("ComputeBufferReadbackResources: WaitForSingleObject(fence) failed");
            }
        }
        LOG_INFO("[ComputeReadback] GPU copy finished (fence %llu waited); mapping READBACK buffer of %u B",
                 static_cast<unsigned long long>(fenceValue), kBufferBytes);

        // READBACK 缓冲上的 Map/Unmap 语义：
        //   * READBACK 堆是 GPU 写入（通过 CopyBufferRegion）、CPU 读取的系统内存。
        //     Map() 返回在 Unmap() 之前有效的 CPU 指针；只有 fence 完成后才合法，
        //     因为此时拷贝肯定完成了。
        //   * pReadRange 说明 CPU 打算读取哪些字节（整个 16384 字节缓冲）。
        //     这是给运行时用于回读缓存/验证的提示；它不拷贝数据。
        //   * Unmap 的 pWrittenRange 告诉运行时 CPU 写了哪些字节。这里为空
        //     （{0, 0}），因为 CPU 只读；声明写入是错误的（在 UPLOAD 缓冲上
        //     写入范围才是刷到 GPU 的内容，但 READBACK 只是 GPU->CPU）。
        //     GPU->CPU only).
        std::vector<common::ReadbackElement> gpuResult(kElementCount);
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, static_cast<SIZE_T>(kBufferBytes)};
        HR(m_readback->Map(0, &readRange, &mapped));
        std::memcpy(gpuResult.data(), mapped, kBufferBytes);
        const D3D12_RANGE emptyWrittenRange{0, 0};
        m_readback->Unmap(0, &emptyWrittenRange);

        CompareAgainstReference(gpuResult, expectFailure);

        // 局部命令列表/分配器现在可以释放：上述 fence 等待已证明 GPU 不再使用它们。
        // （m_cmdList 保留用于每帧 present。）
    }

    // 为当前帧 slot 重置 demo 命令列表。重置后的命令列表会忘记描述符堆、
    // root signature 和 PSO，因此 RenderPresent 每帧重新绑定它们。
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        if (m_fenceEvent != nullptr) {
            CloseHandle(m_fenceEvent);
            m_fenceEvent = nullptr;
        }
        m_fence.Reset();
        m_cmdList.Reset();
        m_presentPipelineState.Reset();
        m_computePipelineState.Reset();
        m_presentRootSignature.Reset();
        m_computeRootSignature.Reset();
        m_descriptorHeap.Reset();
        m_readback.Reset();
        m_output.Reset();
        m_input.Reset();
        m_inputData.clear();
        m_csBytecode.clear();
        m_vsPresentBytecode.clear();
        m_psPresentBytecode.clear();
        m_context = nullptr;
        m_fenceValue = 0;
    }

    bool ExitOk() const { return m_exitOk; }
    bool ValidationRan() const { return m_validated; }

    // --- present pass ---
    ID3D12RootSignature* PresentRootSignature() const { return m_presentRootSignature.Get(); }
    ID3D12PipelineState* PresentPipelineState() const { return m_presentPipelineState.Get(); }
    ID3D12DescriptorHeap* DescriptorHeap() const { return m_descriptorHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE OutputSrvTableHandle() const { return m_outputSrvGpu; }

private:
    static D3D12_RESOURCE_DESC BufferDesc(UINT bytes, D3D12_RESOURCE_FLAGS flags) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Alignment = 0; // let the runtime pick the default alignment
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN; // buffers are untyped; the view supplies the element format
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;
        return desc;
    }

    // =======================================================================
    // 1. 三个缓冲 + 一个包含三个视图的描述符堆
    // =======================================================================
    void CreateBuffersAndViews() {
        ID3D12Device* device = m_context->Device();

        // ---- 输入：UPLOAD 堆，CPU 写一次，GPU 作为 StructuredBuffer (t0) 读取 ----
        // UPLOAD 堆是 CPU 可写系统内存；资源以 GENERIC_READ 创建，因此
        // 计算着色器的 SRV 无需任何状态转换即可读取它。
        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        const D3D12_RESOURCE_DESC inputDesc = BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_NONE);
        HR(device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &inputDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_input)));

        // 映射 UPLOAD 缓冲，拷入确定性输入，以写入范围 Unmap。
        // pReadRange = {0, 0}：CPU 不需要读这块 WRITE_COMBINED 内存（读取
        // 可能很慢）；pWrittenRange = {0, kBufferBytes}：Unmap 刷新 CPU 写入，
        // 使 GPU 看到它们。（持久映射也可以；对一次性输入缓冲，在上传前后映射
        // 更易于推理。）
        void* mappedInput = nullptr;
        const D3D12_RANGE noCpuReads{0, 0};
        HR(m_input->Map(0, &noCpuReads, &mappedInput));
        std::memcpy(mappedInput, m_inputData.data(), kBufferBytes);
        const D3D12_RANGE cpuWroteAll{0, static_cast<SIZE_T>(kBufferBytes)};
        m_input->Unmap(0, &cpuWroteAll);

        // ---- 输出：DEFAULT 堆（VRAM），UAV 写入目标，ALLOW_UNORDERED_ACCESS ----
        // 以 COMMON 创建，而不是 UNORDERED_ACCESS：D3D12 把缓冲资源视为创建时处于
        // COMMON，若你请求 UAV 作为创建状态，调试层会发出 "Ignoring InitialState
        // D3D12_RESOURCE_STATE_UNORDERED_ACCESS ... Buffers are effectively created in state
        // COMMON"。因此 RunValidation 在 Dispatch 之前录制显式
        // COMMON -> UNORDERED_ACCESS 转换；对于缓冲 UAV 写入这也是正确的状态声明。
        // 这个缓冲就是要拷贝到 READBACK 缓冲的缓冲；CPU 不能映射它，
        // 因为 Map() 只对 UPLOAD/READBACK 堆合法。
        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const D3D12_RESOURCE_DESC outputDesc =
            BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &outputDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_output)));

        // ---- 回读：READBACK 堆（CPU 可读系统内存）----
        // READBACK 缓冲只用于 GPU 写 -> CPU 读；它以 COPY_DEST 创建，
        // 即 CopyBufferRegion 写入的位置。它没有 UAV/渲染标志，不能作为计算目标。
        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        const D3D12_RESOURCE_DESC readbackDesc = BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_NONE);
        HR(device->CreateCommittedResource(
            &readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_readback)));

        // ---- 一个 shader 可见的 CBV_SRV_UAV 堆：[0] 输入 SRV、[1] 输出 UAV、[2] 输出 SRV ----
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = 3;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_descriptorHeap)));

        const UINT increment =
            device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart =
            m_descriptorHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart =
            m_descriptorHeap->GetGPUDescriptorHandleForHeapStart();

        D3D12_CPU_DESCRIPTOR_HANDLE inputSrvCpu = cpuStart;
        D3D12_CPU_DESCRIPTOR_HANDLE outputUavCpu = cpuStart;
        outputUavCpu.ptr += increment;
        D3D12_CPU_DESCRIPTOR_HANDLE outputSrvCpu = cpuStart;
        outputSrvCpu.ptr += 2 * increment;

        m_inputSrvGpu = gpuStart;
        m_outputUavGpu = gpuStart;
        m_outputUavGpu.ptr += increment;
        m_outputSrvGpu = gpuStart;
        m_outputSrvGpu.ptr += 2 * increment;

        // 结构化缓冲 SRV：Format = UNKNOWN，StructureByteStride = 16（sizeof float4），
        // NumElements = 1024。输入缓冲和 present 像素着色器只读查看的输出缓冲
        // 使用相同的描述符描述。
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Buffer.FirstElement = 0;
        srvDesc.Buffer.NumElements = kElementCount;
        srvDesc.Buffer.StructureByteStride = kElementStride;
        srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        device->CreateShaderResourceView(m_input.Get(), &srvDesc, inputSrvCpu);
        device->CreateShaderResourceView(m_output.Get(), &srvDesc, outputSrvCpu);

        // 结构化缓冲 UAV：RWStructuredBuffer<float4> -> UNKNOWN 格式 + 16 字节步长。
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_UNKNOWN;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements = kElementCount;
        uavDesc.Buffer.StructureByteStride = kElementStride;
        uavDesc.Buffer.CounterOffsetInBytes = 0;
        uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
        device->CreateUnorderedAccessView(m_output.Get(), nullptr, &uavDesc, outputUavCpu);

        LOG_INFO("[ComputeReadback] buffers: input UPLOAD %u x %u B = %u B (GENERIC_READ, deterministic lattice), output DEFAULT %u B (ALLOW_UNORDERED_ACCESS, COMMON -> UNORDERED_ACCESS before Dispatch), readback READBACK %u B (COPY_DEST); heap entries: [0] input SRV t0, [1] output UAV u0, [2] output SRV t0 for present",
                 kElementCount, kElementStride, kBufferBytes, kBufferBytes, kBufferBytes);
    }

    // =======================================================================
    // 2. Root signature
    // =======================================================================
    void CreateRootSignatures() {
        ID3D12Device* device = m_context->Device();

        // ---- 计算 root signature：b0 常量 + t0 输入 SRV + u0 输出 UAV ----
        {
            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = 1;
            srvRange.BaseShaderRegister = 0; // register(t0) gInput
            srvRange.RegisterSpace = 0;
            srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_DESCRIPTOR_RANGE uavRange{};
            uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavRange.NumDescriptors = 1;
            uavRange.BaseShaderRegister = 0; // register(u0) gOutput
            uavRange.RegisterSpace = 0;
            uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.ShaderRegister = 0; // register(b0) ReadbackParams
            params[0].Constants.RegisterSpace = 0;
            params[0].Constants.Num32BitValues = 4; // 16 bytes: elementCount, elementsPerThread, breakLastElement, padding
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; // compute has no stage-specific enum

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &srvRange; // t0 input
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable.NumDescriptorRanges = 1;
            params[2].DescriptorTable.pDescriptorRanges = &uavRange; // u0 output
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC desc{};
            desc.NumParameters = 3;
            desc.pParameters = params;
            desc.NumStaticSamplers = 0;
            desc.pStaticSamplers = nullptr;
            desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

            ComPtr<ID3DBlob> signature;
            ComPtr<ID3DBlob> error;
            HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
            HR(device->CreateRootSignature(
                0, signature->GetBufferPointer(), signature->GetBufferSize(),
                IID_PPV_ARGS(&m_computeRootSignature)));
        }

        // ---- present root signature：PIXEL 阶段一个 SRV 表（t0），无采样器/常量 ----
        {
            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = 1;
            srvRange.BaseShaderRegister = 0; // register(t0) gOutput in compute_readback_present.hlsl
            srvRange.RegisterSpace = 0;
            srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable.NumDescriptorRanges = 1;
            param.DescriptorTable.pDescriptorRanges = &srvRange;
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

            D3D12_ROOT_SIGNATURE_DESC desc{};
            desc.NumParameters = 1;
            desc.pParameters = &param;
            desc.NumStaticSamplers = 0; // StructuredBuffer reads need no sampler
            desc.pStaticSamplers = nullptr;
            desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

            ComPtr<ID3DBlob> signature;
            ComPtr<ID3DBlob> error;
            HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
            HR(device->CreateRootSignature(
                0, signature->GetBufferPointer(), signature->GetBufferSize(),
                IID_PPV_ARGS(&m_presentRootSignature)));
        }
    }

    // =======================================================================
    // 3. 计算 PSO（compute_readback.cs.cso）+ present PSO（全屏三角形）
    // =======================================================================
    void CreatePipelineStates() {
        m_csBytecode = common::LoadBinaryFile(SHADER_DIR "/compute_readback.cs.cso");
        m_vsPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/compute_readback_present.vs.cso");
        m_psPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/compute_readback_present.ps.cso");

        // -------- 计算 PSO --------
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = m_computeRootSignature.Get();
            desc.CS = {m_csBytecode.data(), m_csBytecode.size()};
            desc.NodeMask = 0;
            desc.CachedPSO = {nullptr, 0};
            desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
            HR(m_context->Device()->CreateComputePipelineState(&desc, IID_PPV_ARGS(&m_computePipelineState)));
        }

        // -------- present PSO：全屏三角形，通过 SRV 读取输出 StructuredBuffer --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsPresentBytecode.data(), m_vsPresentBytecode.size()};
            desc.PS = {m_psPresentBytecode.data(), m_psPresentBytecode.size()};
            // 空输入布局：VSMain 由 SV_VertexID 0..2 构建全屏三角形。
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

            // 无深度附件：全屏三角形每个像素覆盖一次。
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

        LOG_INFO("PSOs created (compute: compute_readback.cs %zu B + b0 16B + t0 input SRV + u0 output UAV; present: compute_readback_present VS %zu B / PS %zu B, CULL NONE, depth off; 32x32 cells = %u elements)",
                 m_csBytecode.size(), m_vsPresentBytecode.size(), m_psPresentBytecode.size(), kElementCount);
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    void CreateSyncObjects() {
        // 用于一次性计算/回读 pass 的专用 fence + 自动重置 Win32 事件。
        // 这里 demo 不使用 context 的每帧 fence：该 fence 把 READBACK 缓冲的 CPU Map()
        // 精确地门控在录制了 Dispatch + CopyBufferRegion 的命令列表上。
        HR(m_context->Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)));
        m_fenceValue = 0;
        m_fenceEvent = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
        if (m_fenceEvent == nullptr) {
            throw std::runtime_error("ComputeBufferReadbackResources: CreateEventExW(fence event) failed");
        }
    }

    // =======================================================================
    // 4. 比较 1024 x 4 个 float 与 CPU 参考（容差 0）
    // =======================================================================
    void CompareAgainstReference(const std::vector<common::ReadbackElement>& gpuResult,
                                 bool expectFailure) {
        std::size_t mismatchedValues = 0;
        std::size_t mismatchedElements = 0;
        std::size_t loggedValues = 0;
        int firstMismatchElement = -1;
        int firstMismatchChannel = -1;

        for (UINT i = 0; i < kElementCount; ++i) {
            const common::ReadbackElement expected = common::ComputeReadbackExpected(m_inputData[i]);
            bool elementMatches = true;
            for (UINT channel = 0; channel < 4; ++channel) {
                const float want = expected.value[channel];
                const float got = gpuResult[i].value[channel];
                // 生成器使每个值都是精确二进制分数，运算是精确算术，因此比较是精确的
                // （容差 0.0f）。真实失败（索引错误、陈旧回读、缺少屏障、着色器 bug）
                // 会表现为非零 float 差；使用小 epsilon 有隐藏它的风险。
                // non-zero float difference; using a small epsilon would risk hiding it.
                if (std::fabs(got - want) > 0.0f) {
                    ++mismatchedValues;
                    elementMatches = false;
                    if (firstMismatchElement < 0) {
                        firstMismatchElement = static_cast<int>(i);
                        firstMismatchChannel = static_cast<int>(channel);
                    }
                    if (loggedValues < 8) {
                        LOG_ERROR("[verify] MISMATCH element %u channel %u: expected %.6f, got %.6f (delta %+.6f)",
                                  i, channel, static_cast<double>(want), static_cast<double>(got),
                                  static_cast<double>(got - want));
                        ++loggedValues;
                    }
                }
            }
            if (!elementMatches) {
                ++mismatchedElements;
            }
        }

        const std::size_t matchedElements = kElementCount - mismatchedElements;
        if (mismatchedValues == 0) {
            // 任务/验收检查要求的精确措辞：N/N 个元素匹配（容差 0）。
            LOG_INFO("[verify] %u/%u elements match (tolerance 0)", kElementCount, kElementCount);
        } else {
            LOG_ERROR("[verify] %zu/%u elements match (tolerance 0); %zu value mismatch(es) in %zu element(s)",
                      matchedElements, kElementCount, mismatchedValues, mismatchedElements);
        }

        if (expectFailure) {
            // 负向对照：--expect-failure 应使着色器恰好在一处（最后一个元素，
            // X 通道：减 1.0）出错，因此检查必须注意到它，进程必须以非零
            // 退出。如果检查仍说 1024/1024 匹配，则负向对照失败，这是测试或
            // 故障注入路径的真实错误。
            const bool exactExpectedFault =
                mismatchedValues == 1 && firstMismatchElement == static_cast<int>(kElementCount - 1) &&
                firstMismatchChannel == 0;
            if (mismatchedValues == 0) {
                LOG_ERROR("[verify] --expect-failure negative control FAILED: shader fault injection produced no mismatch (all %u/%u elements matched); the self-check is not proving anything",
                          kElementCount, kElementCount);
            } else if (exactExpectedFault) {
                LOG_INFO("[verify] --expect-failure negative control OK: caught the deliberate last-element fault at element %u channel %d (expected one less X); exiting non-zero as required",
                         kElementCount - 1, 0);
            } else {
                LOG_ERROR("[verify] --expect-failure negative control: mismatches were detected (%zu value(s) in %zu element(s)) but not the intended single element %u channel 0; exiting non-zero",
                          mismatchedValues, mismatchedElements, kElementCount - 1);
            }
            m_exitOk = false; // negative control always exits non-zero (the check must fail)
        } else {
            m_exitOk = (mismatchedValues == 0);
            if (m_exitOk) {
                LOG_INFO("[verify] PASS: %u/%u elements (%u/%u channels) match the CPU reference exactly; readback path validated",
                         kElementCount, kElementCount, kElementCount * 4, kElementCount * 4);
            } else {
                LOG_ERROR("[verify] FAIL: readback validation found %zu mismatched value(s) in %zu element(s)",
                          mismatchedValues, mismatchedElements);
            }
        }
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_computeRootSignature;
    ComPtr<ID3D12RootSignature> m_presentRootSignature;
    ComPtr<ID3D12PipelineState> m_computePipelineState;
    ComPtr<ID3D12PipelineState> m_presentPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;
    ComPtr<ID3D12DescriptorHeap> m_descriptorHeap;

    ComPtr<ID3D12Resource> m_input;    // UPLOAD heap: deterministic input (t0 SRV)
    ComPtr<ID3D12Resource> m_output;   // DEFAULT heap: compute UAV target (u0) + present SRV (t0)
    ComPtr<ID3D12Resource> m_readback; // READBACK heap: GPU copy destination, CPU Map() read after fence

    D3D12_GPU_DESCRIPTOR_HANDLE m_inputSrvGpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE m_outputUavGpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE m_outputSrvGpu{};

    ComPtr<ID3D12Fence> m_fence;
    UINT64 m_fenceValue = 0;
    HANDLE m_fenceEvent = nullptr;

    std::vector<common::ReadbackElement> m_inputData;
    std::vector<std::uint8_t> m_csBytecode;
    std::vector<std::uint8_t> m_vsPresentBytecode;
    std::vector<std::uint8_t> m_psPresentBytecode;

    bool m_validated = false;
    bool m_expectFailure = false;
    bool m_exitOk = true;
};

} // namespace demo