// ---------------------------------------------------------------------------
// [Compute Buffer Readback] D3D12 resources — buffers, descriptors, PSOs, one-shot validation
//
// This demo is about the GPU -> CPU round trip, not the picture:
//   1. CPU fills a deterministic StructuredBuffer<float4> input (1024 elements, 16 bytes each,
//      16384 bytes total) in an UPLOAD heap.
//   2. Compute shader compute_readback.hlsl (cs_6_0, [numthreads(64,1,1)], Dispatch(2,1,1)):
//      every thread processes 8 elements; out = in * 2.0 + float4(1, 2, 3, 4).
//      The result goes to an RWStructuredBuffer<float4> living in a DEFAULT-heap UAV buffer.
//   3. The UAV buffer is copied into a READBACK-heap buffer with CopyBufferRegion, a fence is
//      signaled and waited on, and only then does the CPU Map() / memcpy / Unmap() it.
//   4. Every one of the 1024 elements is compared against the CPU reference from
//      common::ComputeReadbackExpected() with tolerance 0.
//   5. Every frame, a tiny fullscreen-triangle PSO (compute_readback_present.hlsl) reads the SAME
//      output buffer through a second, SRV descriptor and draws 32x32 colour blocks, so
//      --screenshot / --self-test have real pixels. The validation never reads the swap chain; it
//      reads the compute output bytes only.
//
// Heap choices (the part beginners get wrong):
//   * DEFAULT heap (VRAM): fast GPU UAV access (output buffer), but the CPU CANNOT Map() it.
//     ID3D12Resource::Map works only for UPLOAD and READBACK heaps.
//   * UPLOAD heap (system memory, CPU-write/GPU-read): input buffer. Created in
//     D3D12_RESOURCE_STATE_GENERIC_READ so it can be read as an SRV immediately.
//   * READBACK heap (system memory, GPU-write/CPU-read): copy destination. Created in
//     D3D12_RESOURCE_STATE_COPY_DEST; the GPU copy writes into it and the CPU only reads it.
//
// Buffer descriptors (one shared CBV_SRV_UAV heap, 3 entries):
//   [0] input  SRV (t0)  — structure stride 16, 1024 elements
//   [1] output UAV (u0)  — structure stride 16, 1024 elements
//   [2] output SRV (t0)  — same output buffer again, read-only for the present PS
//
// Root signatures:
//   COMPUTE:
//     param 0: b0 root constants, 4 DWORDs = 16 bytes (ReadbackParams: elementCount,
//              elementsPerThread, breakLastElement, padding)
//     param 1: descriptor table, one SRV (t0) -> input buffer
//     param 2: descriptor table, one UAV (u0) -> output buffer
//     flags: NONE (compute does not use the input assembler, no samplers)
//   PRESENT:
//     param 0: descriptor table, one SRV (t0) -> output buffer (entry [2])
//     flags: ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT (no vertex buffer, but the PSO is a graphics PSO);
//            no static sampler (StructuredBuffer reads need no sampler)
//
// One-shot validation command order (RunValidation):
//   Dispatch(2,1,1) writes output UAV
//     -> (before Dispatch: explicit transition output COMMON -> UNORDERED_ACCESS; a buffer's
//        initial state in CreateCommittedResource is ignored and buffers are effectively COMMON,
//        so the debug layer warns if you pass UNORDERED_ACCESS as the creation state)
//     -> UAV barrier on output (D3D12_RESOURCE_BARRIER_TYPE_UAV): orders the UAV writes so they
//        are visible to subsequent readers/copies before any other barrier or copy is issued
//     -> transition output: UNORDERED_ACCESS -> COPY_SOURCE
//     -> CopyBufferRegion(readback, 0, output, 0, 16384)
//     -> transition output: COPY_SOURCE -> PIXEL_SHADER_RESOURCE (ready for the present SRV;
//        it stays in this state for the rest of the demo, since the compute pass runs only once)
//     -> Close + ExecuteCommandLists; queue Signal(fence, value)
//     -> CPU waits on fence event before Map() (NOT before the copy is enqueued: waiting must
//        happen on the GPU-completion signal, otherwise Map() could read stale bytes)
//     -> Map(readRange=[0, 16384]) / memcpy / Unmap(writtenRange=[0, 0]) (CPU only reads)
//     -> compare 1024 x 4 floats against the CPU reference.
//
// D3D12 <-> Vulkan mapping (Vulkan implementation pending; same shader layout):
//   STRUCTURED_BUFFER input SRV (t0)             <-> storage buffer (read-only), set 0 binding 0
//   STRUCTURED_BUFFER output UAV (u0)            <-> storage buffer (read-write), set 0 binding 1
//   b0 root constants 16 B                        <-> vkCmdPushConstants(16 B, COMPUTE)
//   Dispatch(2, 1, 1) with [numthreads(64,1,1)]   <-> vkCmdDispatch(2, 1, 1)
//   UAV barrier + UNORDERED_ACCESS->COPY_SOURCE   <-> COMPUTE_SHADER|TRANSFER shader-write/read
//                                                    memory barrier + buffer usage/queue sync
//   CopyBufferRegion to READBACK heap             <-> vkCmdCopyBuffer to host-visible/coherent buffer
//   fence waited before Map()                     <-> vkWaitForFences (or queue idle) before mapping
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
    // Must match shaders/compute_readback.hlsl and common/DemoAssets.h.
    static constexpr UINT kElementCount = common::kComputeReadbackElementCount;         // 1024
    static constexpr UINT kElementsPerThread = common::kComputeReadbackElementsPerThread; // 8
    static constexpr UINT kThreadGroupSize = common::kComputeReadbackThreadGroupSize;   // 64
    static constexpr UINT kElementStride = common::kComputeReadbackElementStride;       // 16 bytes
    static constexpr UINT kBufferBytes = kElementCount * kElementStride;                // 16384 bytes
    // ceil(1024 / (64 * 8)) = 2 groups; the shader guards index < elementCount for other sizes.
    static constexpr UINT kDispatchGroups = (kElementCount + kThreadGroupSize * kElementsPerThread - 1) /
                                            (kThreadGroupSize * kElementsPerThread);

    // Must match ReadbackParams in shaders/compute_readback.hlsl: 4 DWORDs = 16 bytes (b0 root constants).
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

    // Runs the compute pass ONCE, copies the output buffer into the READBACK buffer, waits for
    // the copy to finish on the GPU, maps the readback memory, compares every float against the
    // CPU reference (tolerance 0), and logs the result. expectFailure injects the shader's
    // deliberate last-element fault and expects the comparison to catch it (the process then exits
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

        // ---- record the one-shot compute + copy command list ----
        ID3D12DescriptorHeap* heaps[] = {m_descriptorHeap.Get()};
        cmdList->SetDescriptorHeaps(1, heaps);

        ReadbackParams params{};
        params.elementCount = kElementCount;
        params.elementsPerThread = kElementsPerThread;
        params.breakLastElement = expectFailure ? 1u : 0u;
        params.padding = 0u;

        cmdList->SetComputeRootSignature(m_computeRootSignature.Get());
        cmdList->SetPipelineState(m_computePipelineState.Get());
        // b0: 4 DWORDs = 16 bytes (elementCount, elementsPerThread, breakLastElement, padding).
        cmdList->SetComputeRoot32BitConstants(0, 4, &params, 0);
        // Root parameter 1: input SRV descriptor table (t0) -> descriptor heap entry [0].
        cmdList->SetComputeRootDescriptorTable(1, m_inputSrvGpu);
        // Root parameter 2: output UAV descriptor table (u0) -> descriptor heap entry [1].
        cmdList->SetComputeRootDescriptorTable(2, m_outputUavGpu);

        // The output buffer was created in COMMON (see CreateBuffersAndViews: D3D12 ignores the
        // InitialState of BUFFER resources and the debug layer warns if UNORDERED_ACCESS is passed
        // at creation time). Declare the transition to UNORDERED_ACCESS explicitly before the
        // Dispatch writes it through the UAV; the matching transition to COPY_SOURCE follows the
        // UAV barrier below, so the state sequence is COMMON -> UNORDERED_ACCESS -> COPY_SOURCE.
        D3D12_RESOURCE_BARRIER outputToUav{};
        outputToUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        outputToUav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        outputToUav.Transition.pResource = m_output.Get();
        outputToUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        outputToUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        outputToUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cmdList->ResourceBarrier(1, &outputToUav);

        // 64x1x1 threads/group, 8 elements per thread -> 2 groups x 64 threads x 8 = 1024.
        cmdList->Dispatch(kDispatchGroups, 1, 1);

        LOG_INFO("[ComputeReadback] Dispatch(%u, 1, 1) with [numthreads(%u, 1, 1)] x %u elements/thread = %u elements; breakLastElement=%u",
                 kDispatchGroups, kThreadGroupSize, kElementsPerThread,
                 kDispatchGroups * kThreadGroupSize * kElementsPerThread, params.breakLastElement);

        // UAV barrier: the compute shader just wrote m_output through its UAV. Before another
        // unit (here the copy engine reading it in COPY_SOURCE state) consumes those writes, a UAV
        // barrier orders the unordered-access writes and makes them visible. Without it, the
        // copy could observe partially written / stale data (and the debug layer can flag the
        // hazard). This is separate from the state transition below: the barrier orders the UAV
        // writes, the transition changes the resource state so CopyBufferRegion is legal.
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = m_output.Get();
        cmdList->ResourceBarrier(1, &uavBarrier);

        // CopyBufferRegion requires the source buffer to be in COPY_SOURCE state (it is currently
        // UNORDERED_ACCESS after the dispatch). The destination READBACK buffer was created in
        // COPY_DEST and never leaves that state.
        D3D12_RESOURCE_BARRIER toCopySource{};
        toCopySource.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopySource.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        toCopySource.Transition.pResource = m_output.Get();
        toCopySource.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopySource.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        toCopySource.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmdList->ResourceBarrier(1, &toCopySource);

        // GPU-side copy of the whole 16384-byte result into the READBACK heap. No CPU involvement,
        // no Map yet: this only records the copy on the command list.
        cmdList->CopyBufferRegion(m_readback.Get(), 0, m_output.Get(), 0, kBufferBytes);

        // The compute pass runs once; afterwards the same output buffer is read every frame by the
        // present pixel shader through an SRV, which requires PIXEL_SHADER_RESOURCE state. Leave it
        // there permanently (the next validation run would need to transition back if re-run).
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

        // Fence: Signal(value) is queued AFTER the command list, so the fence reaches 'value' only
        // after Dispatch + UAV barrier + CopyBufferRegion have completed on the GPU. The CPU must
        // wait for that signal before Map(); mapping earlier would race with the GPU copy and read
        // whatever happened to be in system memory (usually zeros or stale bytes).
        const UINT64 fenceValue = ++m_fenceValue;
        HR(m_context->Queue()->Signal(m_fence.Get(), fenceValue));
        if (m_fence->GetCompletedValue() < fenceValue) {
            // Register the wait BEFORE checking/completing via SetEventOnCompletion; with an
            // auto-reset event a signal between the check and the wait is remembered by the kernel
            // and wakes WaitForSingleObject immediately.
            HR(m_fence->SetEventOnCompletion(fenceValue, m_fenceEvent));
            const DWORD waitResult = WaitForSingleObject(m_fenceEvent, INFINITE);
            if (waitResult != WAIT_OBJECT_0) {
                throw std::runtime_error("ComputeBufferReadbackResources: WaitForSingleObject(fence) failed");
            }
        }
        LOG_INFO("[ComputeReadback] GPU copy finished (fence %llu waited); mapping READBACK buffer of %u B",
                 static_cast<unsigned long long>(fenceValue), kBufferBytes);

        // Map/Unmap semantics on a READBACK buffer:
        //   * READBACK heap is system memory that the GPU writes (via CopyBufferRegion) and the CPU
        //     reads. Map() returns a CPU pointer valid until Unmap(); it is only legal now that the
        //     fence has completed, so the copy has definitely finished.
        //   * pReadRange says which bytes the CPU intends to READ (the whole 16384-byte buffer).
        //     This is a hint to the runtime for readback caching/validation; it does not copy data.
        //   * Unmap's pWrittenRange tells the runtime which bytes the CPU WROTE. It is empty
        //     ({0, 0}) because this CPU only reads; declaring writes would be wrong (and on an
        //     UPLOAD buffer the written range is what gets flushed to the GPU, but READBACK is
        //     GPU->CPU only).
        std::vector<common::ReadbackElement> gpuResult(kElementCount);
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, static_cast<SIZE_T>(kBufferBytes)};
        HR(m_readback->Map(0, &readRange, &mapped));
        std::memcpy(gpuResult.data(), mapped, kBufferBytes);
        const D3D12_RANGE emptyWrittenRange{0, 0};
        m_readback->Unmap(0, &emptyWrittenRange);

        CompareAgainstReference(gpuResult, expectFailure);

        // Local command list/allocator can be released now: the fence wait above proved the GPU is
        // done with them. (m_cmdList remains for per-frame present.)
    }

    // Resets the demo command list for this frame slot. A reset command list forgets descriptor
    // heaps, root signature and PSO, so RenderPresent binds them again each frame.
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
    // 1. Three buffers + one descriptor heap with three views
    // =======================================================================
    void CreateBuffersAndViews() {
        ID3D12Device* device = m_context->Device();

        // ---- input: UPLOAD heap, CPU writes once, GPU reads as StructuredBuffer (t0) ----
        // UPLOAD heap is CPU-writable system memory; the resource is created in GENERIC_READ so
        // the compute shader's SRV can read it without any state transition.
        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        const D3D12_RESOURCE_DESC inputDesc = BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_NONE);
        HR(device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &inputDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_input)));

        // Map the UPLOAD buffer, copy the deterministic input in, Unmap with the written range.
        // pReadRange = {0, 0}: the CPU does not need to read this WRITE_COMBINED memory (reading
        // could be slow); pWrittenRange = {0, kBufferBytes}: Unmap flushes the CPU writes so the
        // GPU sees them. (A persistent Map would also work; mapping around the upload is simpler
        // to reason about for a one-shot input buffer.)
        void* mappedInput = nullptr;
        const D3D12_RANGE noCpuReads{0, 0};
        HR(m_input->Map(0, &noCpuReads, &mappedInput));
        std::memcpy(mappedInput, m_inputData.data(), kBufferBytes);
        const D3D12_RANGE cpuWroteAll{0, static_cast<SIZE_T>(kBufferBytes)};
        m_input->Unmap(0, &cpuWroteAll);

        // ---- output: DEFAULT heap (VRAM), UAV write target, ALLOW_UNORDERED_ACCESS ----
        // Created in COMMON, not UNORDERED_ACCESS: D3D12 treats buffer resources as COMMON at
        // creation and the debug layer emits "Ignoring InitialState D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        // ... Buffers are effectively created in state COMMON" if you ask for UAV as the creation
        // state. RunValidation therefore records an explicit COMMON -> UNORDERED_ACCESS transition
        // before the Dispatch; this is also the correct state declaration for a buffer UAV write.
        // This buffer is the one that will be copied to the READBACK buffer; it cannot be mapped
        // by the CPU because Map() is only legal on UPLOAD/READBACK heaps.
        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const D3D12_RESOURCE_DESC outputDesc =
            BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &outputDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_output)));

        // ---- readback: READBACK heap (CPU-readable system memory) ----
        // A READBACK buffer is GPU-write -> CPU-read only; it is created in COPY_DEST, which is
        // where CopyBufferRegion writes. It has no UAV/render flags and cannot be a compute target.
        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        const D3D12_RESOURCE_DESC readbackDesc = BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_NONE);
        HR(device->CreateCommittedResource(
            &readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_readback)));

        // ---- one shader-visible CBV_SRV_UAV heap: [0] input SRV, [1] output UAV, [2] output SRV ----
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

        // Structured buffer SRV: Format = UNKNOWN, StructureByteStride = 16 (sizeof float4),
        // NumElements = 1024. The same descriptor description is used for the input buffer and
        // for the output buffer viewed read-only by the present pixel shader.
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

        // Structured buffer UAV: RWStructuredBuffer<float4> -> UNKNOWN format + 16-byte stride.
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
    // 2. Root signatures
    // =======================================================================
    void CreateRootSignatures() {
        ID3D12Device* device = m_context->Device();

        // ---- compute root signature: b0 constants + t0 input SRV + u0 output UAV ----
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

        // ---- present root signature: one SRV table (t0) in the PIXEL stage, no sampler/constants ----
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
    // 3. Compute PSO (compute_readback.cs.cso) + present PSO (fullscreen triangle)
    // =======================================================================
    void CreatePipelineStates() {
        m_csBytecode = common::LoadBinaryFile(SHADER_DIR "/compute_readback.cs.cso");
        m_vsPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/compute_readback_present.vs.cso");
        m_psPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/compute_readback_present.ps.cso");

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

        // -------- present PSO: fullscreen triangle reading the output StructuredBuffer as SRV --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsPresentBytecode.data(), m_vsPresentBytecode.size()};
            desc.PS = {m_psPresentBytecode.data(), m_psPresentBytecode.size()};
            // Empty input layout: VSMain builds the fullscreen triangle from SV_VertexID 0..2.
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

            // No depth attachment: the fullscreen triangle covers every pixel once.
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
        // Dedicated fence + auto-reset Win32 event for the one-shot compute/readback pass. The
        // demo does not use the context's per-frame fence here: this fence gates CPU Map() of the
        // READBACK buffer on the exact command list that recorded Dispatch + CopyBufferRegion.
        HR(m_context->Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)));
        m_fenceValue = 0;
        m_fenceEvent = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
        if (m_fenceEvent == nullptr) {
            throw std::runtime_error("ComputeBufferReadbackResources: CreateEventExW(fence event) failed");
        }
    }

    // =======================================================================
    // 4. Compare 1024 x 4 floats against the CPU reference (tolerance 0)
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
                // The generator makes every value an exact binary fraction and the operation is
                // exact arithmetic, so the comparison is exact (tolerance 0.0f). A real failure
                // (wrong index, stale readback, missing barrier, shader bug) shows up as a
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
            // Exact phrasing required by the task/acceptance check: N/N elements match (tolerance 0).
            LOG_INFO("[verify] %u/%u elements match (tolerance 0)", kElementCount, kElementCount);
        } else {
            LOG_ERROR("[verify] %zu/%u elements match (tolerance 0); %zu value mismatch(es) in %zu element(s)",
                      matchedElements, kElementCount, mismatchedValues, mismatchedElements);
        }

        if (expectFailure) {
            // Negative control: --expect-failure is supposed to make the shader wrong at exactly
            // one place (last element, channel X: minus 1.0), so the check MUST notice it and the
            // process MUST exit non-zero. If the check still says 1024/1024 match, the negative
            // control failed and that is a real error in the test or in the fault-injection path.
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