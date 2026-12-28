// ---------------------------------------------------------------------------
// [Compute Buffer Readback] Vulkan resources — buffers, descriptor sets, pipelines,
// one-shot compute + copy + fence + map + numeric validation
//
// Vulkan twin of the D3D12 side (d3d12/ComputeBufferReadbackResources.h). The point is the
// GPU -> CPU round trip, not the picture:
//   1. CPU fills a deterministic input buffer (1024 elements, 16 bytes each = 16384 B) in
//      HOST_VISIBLE | HOST_COHERENT memory (D3D12: UPLOAD heap).
//   2. Compute shader compute_readback.cs.spv (entry "main", [numthreads(64,1,1)],
//      vkCmdDispatch(2,1,1)): every thread processes 8 elements; out = in * 2 + float4(1,2,3,4).
//      Input is set 0 binding 0 (read-only storage buffer), output is set 0 binding 1 (read-write
//      storage buffer) living in DEVICE_LOCAL memory (D3D12: DEFAULT heap UAV buffer).
//      The 16-byte ReadbackParams block goes through vkCmdPushConstants
//      (D3D12: b0 root constants, SetComputeRoot32BitConstants(0, 4, &params, 0)).
//   3. A buffer memory barrier makes the compute writes visible to the transfer stage
//      (and to the fragment stage that reads the same buffer later); vkCmdCopyBuffer copies
//      the 16384-byte output into a HOST_VISIBLE | HOST_COHERENT staging buffer
//      (D3D12: UAV barrier + UNORDERED_ACCESS->COPY_SOURCE + CopyBufferRegion into READBACK heap).
//   4. A dedicated VkFence is signaled by that submit; vkWaitForFences before vkMapMemory.
//      Only after the fence completes does the CPU memcpy the staging bytes and compare every
//      one of the 1024 elements against common::ComputeReadbackExpected() with tolerance 0.
//   5. Every frame a fullscreen triangle (compute_readback_present.hlsl) reads the SAME output
//      buffer through the present descriptor set (set 0 binding 0, storage buffer read-only in
//      the fragment stage; D3D12: second SRV descriptor) and draws 32x32 colour blocks.
//      The output buffer is never written again after the one-shot validation, so the present
//      pass needs no per-frame barrier and only one vkCmdDraw(cmd, 3, 1, 0, 0).
//
// Vulkan traps spelled out in the code below:
//   * the staging buffer must be HOST_VISIBLE (HOST_COHERENT avoids an explicit
//     vkInvalidateMappedMemoryRanges; a non-coherent type would need it after the fence wait
//     and before reading, with offset/size aligned to nonCoherentAtomSize);
//   * the compute -> copy dependency is a VkBufferMemoryBarrier with SHADER_WRITE ->
//     TRANSFER_READ (not a bare VkMemoryBarrier that forgets the buffer and access masks), and
//     both queue families are the same (graphics) family, so VK_QUEUE_FAMILY_IGNORED is valid;
//   * dispatch and copy are recorded in the same command buffer, so the barrier's stage masks
//     are COMPUTE_SHADER -> TRANSFER (not e.g. TOP_OF_PIPE -> BOTTOM_OF_PIPE);
//   * the fence wait must happen BEFORE vkMapMemory; vkDeviceWaitIdle alone would not be a
//     per-submission proof, and the fence wait is what makes the copy results visible;
//   * buffer memory is not in a layout, so there is no image layout transition here: the
//     D3D12 UNORDERED_ACCESS -> COPY_SOURCE -> PIXEL_SHADER_RESOURCE state dance collapses to
//     access masks on the same buffer.
//
// Vulkan <-> D3D12 mapping:
//   StructuredBuffer<float4> input SRV (t0)            <-> set 0 binding 0 STORAGE_BUFFER (read-only), compute stage
//   RWStructuredBuffer<float4> output UAV (u0)         <-> set 0 binding 1 STORAGE_BUFFER (read-write), compute stage
//   b0 root constants 16 B                             <-> vkCmdPushConstants(16 B, VK_SHADER_STAGE_COMPUTE_BIT)
//   Dispatch(2, 1, 1) with [numthreads(64,1,1)]        <-> vkCmdDispatch(2, 1, 1)
//   UAV barrier + UNORDERED_ACCESS -> COPY_SOURCE      <-> VkBufferMemoryBarrier SHADER_WRITE -> TRANSFER_READ
//                                                        (plus TRANSFER_READ in the same barrier)
//   CopyBufferRegion to READBACK heap                  <-> vkCmdCopyBuffer to HOST_VISIBLE|HOST_COHERENT staging
//   fence Signaled/WaitForSingleObject before Map      <-> vkQueueSubmit + vkWaitForFences before vkMapMemory
//   output SRV (t0) in the present PS                  <-> set 0 binding 0 STORAGE_BUFFER, fragment stage
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "DemoAssets.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"

namespace demo {

class ComputeBufferReadbackResources {
public:
    // Must match shaders/compute_readback.hlsl and common/DemoAssets.h.
    static constexpr uint32_t kElementCount = common::kComputeReadbackElementCount;          // 1024
    static constexpr uint32_t kElementsPerThread = common::kComputeReadbackElementsPerThread; // 8
    static constexpr uint32_t kThreadGroupSize = common::kComputeReadbackThreadGroupSize;    // 64
    static constexpr uint32_t kElementStride = common::kComputeReadbackElementStride;        // 16 bytes
    static constexpr uint32_t kBufferBytes = kElementCount * kElementStride;                 // 16384 bytes
    // ceil(1024 / (64 * 8)) = 2 groups; the shader guards index < elementCount for other sizes.
    static constexpr uint32_t kDispatchGroups = (kElementCount + kThreadGroupSize * kElementsPerThread - 1) /
                                                (kThreadGroupSize * kElementsPerThread);

    // Must match ReadbackParams in shaders/compute_readback.hlsl: 4 uint = 16 bytes.
    // D3D12 passes the same block as b0 root constants; Vulkan as a 16-byte push constant range
    // with VK_SHADER_STAGE_COMPUTE_BIT.
    struct ReadbackParams {
        uint32_t elementCount;      // 1024
        uint32_t elementsPerThread; // 8
        uint32_t breakLastElement;  // 0 = correct; 1 = deliberate last-element X fault (--expect-failure)
        uint32_t padding;           // 0; keeps the block at 16 bytes
    };
    static_assert(sizeof(ReadbackParams) == 16, "ReadbackParams must be 16 bytes (4 push constant words)");

    void Init(vk::Context& context) {
        m_context = &context;
        m_inputData = common::GenerateComputeReadbackInput();
        CreateBuffers();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // Runs the compute pass ONCE, copies the output buffer into the host-visible staging buffer,
    // waits on a dedicated fence, maps the staging memory, compares every float against the CPU
    // reference (tolerance 0), and logs the result. expectFailure sets breakLastElement = 1 so the
    // shader drops the final +1 on the last element's X; the comparison must catch exactly that
    // mismatch and the process must exit non-zero (the negative control must NOT look like PASS).
    void RunValidation(bool expectFailure) {
        if (m_validated) {
            return;
        }
        m_validated = true;
        m_expectFailure = expectFailure;

        VkDevice device = m_context->Device();
        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);

        // Transient command pool + one-shot command buffer + dedicated fence, released at the end
        // of this function once the fence says the GPU is done with them (D3D12: local allocator,
        // command list and fence; m_context's per-frame command buffers/fences are untouched).
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = m_context->GraphicsQueueFamily();
        VkCommandPool pool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));

        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.commandPool = pool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdAlloc, &cmd));

        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence = VK_NULL_HANDLE;
        VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &fence));

        // ---- record the one-shot compute + copy command buffer ----
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // Host writes to the coherent input buffer happened before vkQueueSubmit; this explicit
        // HOST_WRITE -> SHADER_READ barrier documents and guarantees that the compute shader sees
        // the lattice (a memory dependency across the host/device domains).
        VkBufferMemoryBarrier hostToShader{};
        hostToShader.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        hostToShader.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        hostToShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        hostToShader.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; // host has no queue family
        hostToShader.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; // same graphics queue family
        hostToShader.buffer = m_inputBuffer;
        hostToShader.offset = 0;
        hostToShader.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 1, &hostToShader, 0, nullptr);

        ReadbackParams params{};
        params.elementCount = kElementCount;
        params.elementsPerThread = kElementsPerThread;
        params.breakLastElement = expectFailure ? 1u : 0u;
        params.padding = 0u;

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_computePipeline);
        // Set 0: binding 0 input (read-only storage buffer), binding 1 output (read-write storage buffer).
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_computePipelineLayout,
                                0, 1, &m_computeDescriptorSet, 0, nullptr);
        // 16-byte push constants (D3D12: SetComputeRoot32BitConstants(0, 4, &params, 0)).
        vkCmdPushConstants(cmd, m_computePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(params), &params);

        // 64x1x1 threads/group, 8 elements per thread -> 2 groups x 64 threads x 8 = 1024.
        vkCmdDispatch(cmd, kDispatchGroups, 1, 1);

        LOG_INFO("[ComputeReadback] Dispatch(%u, 1, 1) with [numthreads(%u, 1, 1)] x %u elements/thread = %u elements; breakLastElement=%u",
                 kDispatchGroups, kThreadGroupSize, kElementsPerThread,
                 kDispatchGroups * kThreadGroupSize * kElementsPerThread, params.breakLastElement);

        // Compute -> copy dependency (D3D12: UAV barrier + UNORDERED_ACCESS -> COPY_SOURCE):
        //   * srcStage COMPUTE_SHADER / SHADER_WRITE waits for the dispatch's storage-buffer writes;
        //   * dstStage TRANSFER / TRANSFER_READ makes them visible to vkCmdCopyBuffer;
        //   * dstStage FRAGMENT_SHADER / SHADER_READ also covers the later present pass, which
        //     reads the SAME output buffer from the fragment stage every frame (the buffer is
        //     never written again, so no further barriers are needed for it).
        // This is a VkBufferMemoryBarrier naming the output buffer and both access masks; a plain
        // VkMemoryBarrier would leave the access types implicit and is easier to get wrong.
        VkBufferMemoryBarrier computeToReaders{};
        computeToReaders.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        computeToReaders.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        computeToReaders.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        computeToReaders.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; // graphics family only
        computeToReaders.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        computeToReaders.buffer = m_outputBuffer;
        computeToReaders.offset = 0;
        computeToReaders.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 1, &computeToReaders, 0, nullptr);

        // GPU-side copy of the whole 16384-byte result into the host-visible staging buffer
        // (D3D12: CopyBufferRegion into the READBACK heap). No CPU involvement, no map yet.
        VkBufferCopy copyRegion{};
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = kBufferBytes;
        vkCmdCopyBuffer(cmd, m_outputBuffer, m_readbackBuffer, 1, &copyRegion);

        // Transfer write -> host read: makes the copy's writes visible to the host domain before
        // the fence signals, so vkMapMemory + memcpy after vkWaitForFences cannot race the copy.
        // (The staging memory is HOST_COHERENT, so no vkInvalidateMappedMemoryRanges is required;
        // with a non-coherent memory type an invalidate of [0, kBufferBytes) would be mandatory.)
        VkBufferMemoryBarrier transferToHost{};
        transferToHost.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        transferToHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        transferToHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        transferToHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transferToHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transferToHost.buffer = m_readbackBuffer;
        transferToHost.offset = 0;
        transferToHost.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, nullptr, 1, &transferToHost, 0, nullptr);

        VK_CHECK(vkEndCommandBuffer(cmd));

        // Submit on the graphics queue with the dedicated fence. No semaphores: this submission
        // does not touch the swap chain; the CPU simply waits for this exact command buffer.
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, fence));

        // Fence wait BEFORE map (D3D12: fence->SetEventOnCompletion + WaitForSingleObject before
        // Map). Waiting only for the queue to be idle at some unrelated point would not prove this
        // copy finished; the fence is signaled after Dispatch + barrier + vkCmdCopyBuffer.
        VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
        LOG_INFO("[ComputeReadback] GPU copy finished (VkFence signaled); mapping HOST_VISIBLE|HOST_COHERENT READBACK buffer of %u B",
                 kBufferBytes);

        // vkMapMemory over [0, kBufferBytes] returns a CPU pointer; HOST_COHERENT means the CPU
        // reads exactly what the GPU wrote, with no explicit invalidate call. Unmap has no range
        // to flush because this CPU only reads (D3D12: Map(readRange) / Unmap(emptyWrittenRange)).
        std::vector<common::ReadbackElement> gpuResult(kElementCount);
        void* mapped = nullptr;
        VK_CHECK(vkMapMemory(device, m_readbackMemory, 0, kBufferBytes, 0, &mapped));
        std::memcpy(gpuResult.data(), mapped, kBufferBytes);
        vkUnmapMemory(device, m_readbackMemory);

        // The fence wait above proved the GPU is done with the local command buffer and fence.
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr); // also frees cmd

        CompareAgainstReference(gpuResult, expectFailure);
    }

    // --- present pass accessors (the demo records the fullscreen draw each frame) ---
    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_presentDescriptorSet; }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: pipelines reference their layouts; the
        // pipeline layouts reference the descriptor set layouts; the pools own the sets; the
        // sets reference the buffers; the buffers own their memory.
        if (m_presentPipeline) vkDestroyPipeline(device, m_presentPipeline, nullptr);
        if (m_computePipeline) vkDestroyPipeline(device, m_computePipeline, nullptr);
        if (m_presentPipelineLayout) vkDestroyPipelineLayout(device, m_presentPipelineLayout, nullptr);
        if (m_computePipelineLayout) vkDestroyPipelineLayout(device, m_computePipelineLayout, nullptr);
        if (m_presentDescriptorPool) vkDestroyDescriptorPool(device, m_presentDescriptorPool, nullptr);
        if (m_presentSetLayout) vkDestroyDescriptorSetLayout(device, m_presentSetLayout, nullptr);
        if (m_computeDescriptorPool) vkDestroyDescriptorPool(device, m_computeDescriptorPool, nullptr);
        if (m_computeSetLayout) vkDestroyDescriptorSetLayout(device, m_computeSetLayout, nullptr);
        if (m_readbackBuffer) vkDestroyBuffer(device, m_readbackBuffer, nullptr);
        if (m_readbackMemory) vkFreeMemory(device, m_readbackMemory, nullptr);
        if (m_outputBuffer) vkDestroyBuffer(device, m_outputBuffer, nullptr);
        if (m_outputMemory) vkFreeMemory(device, m_outputMemory, nullptr);
        if (m_inputBuffer) vkDestroyBuffer(device, m_inputBuffer, nullptr);
        if (m_inputMemory) vkFreeMemory(device, m_inputMemory, nullptr);

        m_presentPipeline = VK_NULL_HANDLE;
        m_computePipeline = VK_NULL_HANDLE;
        m_presentPipelineLayout = VK_NULL_HANDLE;
        m_computePipelineLayout = VK_NULL_HANDLE;
        m_presentDescriptorPool = VK_NULL_HANDLE;
        m_presentSetLayout = VK_NULL_HANDLE;
        m_presentDescriptorSet = VK_NULL_HANDLE;
        m_computeDescriptorPool = VK_NULL_HANDLE;
        m_computeSetLayout = VK_NULL_HANDLE;
        m_computeDescriptorSet = VK_NULL_HANDLE;
        m_readbackBuffer = VK_NULL_HANDLE;
        m_readbackMemory = VK_NULL_HANDLE;
        m_outputBuffer = VK_NULL_HANDLE;
        m_outputMemory = VK_NULL_HANDLE;
        m_inputBuffer = VK_NULL_HANDLE;
        m_inputMemory = VK_NULL_HANDLE;
        m_inputData.clear();
        m_context = nullptr;
    }

    bool ExitOk() const { return m_exitOk; }
    bool ValidationRan() const { return m_validated; }

private:
    // =======================================================================
    // 1. Three buffers, three memory kinds
    // =======================================================================
    void CreateBuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        // ---- input: HOST_VISIBLE | HOST_COHERENT, STORAGE_BUFFER ----
        // CPU-writable system memory the compute shader reads as a storage buffer
        // (D3D12: UPLOAD heap StructuredBuffer SRV).
        CreateBuffer(kBufferBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     m_inputBuffer, m_inputMemory);
        void* mappedInput = nullptr;
        VK_CHECK(vkMapMemory(device, m_inputMemory, 0, kBufferBytes, 0, &mappedInput));
        std::memcpy(mappedInput, m_inputData.data(), kBufferBytes);
        // HOST_COHERENT: the unmap is automatically flushed to the device; a non-coherent type
        // would need vkFlushMappedMemoryRanges here instead.
        vkUnmapMemory(device, m_inputMemory);

        // ---- output: DEVICE_LOCAL, STORAGE_BUFFER | TRANSFER_SRC ----
        // Lives in VRAM and is both the compute shader's read-write storage buffer and the
        // source of vkCmdCopyBuffer (D3D12: DEFAULT heap buffer with ALLOW_UNORDERED_ACCESS,
        // later in COPY_SOURCE state and finally read as SRV).
        CreateBuffer(kBufferBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, m_outputBuffer, m_outputMemory);

        // ---- readback staging: HOST_VISIBLE | HOST_COHERENT, TRANSFER_DST ----
        // CPU-readable system memory the GPU copies into (D3D12: READBACK heap, COPY_DEST).
        // HOST_COHERENT is the reason the CPU map after the fence needs no invalidate call.
        CreateBuffer(kBufferBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     m_readbackBuffer, m_readbackMemory);

        LOG_INFO("[ComputeReadback] buffers: input HOST_VISIBLE|HOST_COHERENT %u x %u B = %u B (STORAGE_BUFFER, deterministic lattice), output DEVICE_LOCAL %u B (STORAGE_BUFFER|TRANSFER_SRC), readback HOST_VISIBLE|HOST_COHERENT %u B (TRANSFER_DST); sets: compute set 0 b0 input / b1 output, present set 0 b0 output",
                 kElementCount, kElementStride, kBufferBytes, kBufferBytes, kBufferBytes);
    }

    void CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
                      VkBuffer& buffer, VkDeviceMemory& memory) {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = size;
        bufferInfo.usage = usage;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE; // used by one queue family only
        VK_CHECK(vkCreateBuffer(device, &bufferInfo, nullptr, &buffer));

        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, buffer, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits, properties);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &memory));
        VK_CHECK(vkBindBufferMemory(device, buffer, memory, 0));
    }

    // =======================================================================
    // 2. Descriptor sets (two layouts, one set each)
    //      COMPUTE set (m_computeSetLayout, bound by the compute pipeline layout):
    //        binding 0: STORAGE_BUFFER  stage COMPUTE  (gInput,  [[vk::binding(0, 0)]])
    //        binding 1: STORAGE_BUFFER  stage COMPUTE  (gOutput, [[vk::binding(1, 0)]])
    //      PRESENT set (m_presentSetLayout, bound by the present pipeline layout):
    //        binding 0: STORAGE_BUFFER  stage FRAGMENT (gOutput, [[vk::binding(0, 0)]], read-only)
    //    D3D12 counterpart: one shader-visible CBV_SRV_UAV heap with three descriptors over two
    //    buffers — [0] input SRV (t0), [1] output UAV (u0), [2] output SRV (t0) — bound through
    //    two different root signatures. Vulkan has no SRV/UAV distinction in the descriptor type:
    //    both are STORAGE_BUFFER, and what the shader may do is fixed by how HLSL declared it
    //    (StructuredBuffer -> read-only, RWStructuredBuffer -> read-write).
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        // --- compute set: binding 0 input + binding 1 output, compute stage ---
        {
            VkDescriptorSetLayoutBinding bindings[2]{};
            bindings[0].binding = 0;
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            bindings[1].binding = 1;
            bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            VkDescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            layoutInfo.bindingCount = 2;
            layoutInfo.pBindings = bindings;
            VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_computeSetLayout));

            VkDescriptorPoolSize poolSize{};
            poolSize.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            poolSize.descriptorCount = 2;
            VkDescriptorPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &poolSize;
            VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_computeDescriptorPool));

            VkDescriptorSetAllocateInfo setAlloc{};
            setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            setAlloc.descriptorPool = m_computeDescriptorPool;
            setAlloc.descriptorSetCount = 1;
            setAlloc.pSetLayouts = &m_computeSetLayout;
            VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_computeDescriptorSet));

            VkDescriptorBufferInfo inputInfo{};
            inputInfo.buffer = m_inputBuffer;
            inputInfo.offset = 0;
            inputInfo.range = VK_WHOLE_SIZE;
            VkDescriptorBufferInfo outputInfo{};
            outputInfo.buffer = m_outputBuffer;
            outputInfo.offset = 0;
            outputInfo.range = VK_WHOLE_SIZE;

            VkWriteDescriptorSet writes[2]{};
            writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[0].dstSet = m_computeDescriptorSet;
            writes[0].dstBinding = 0;
            writes[0].dstArrayElement = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[0].pBufferInfo = &inputInfo;
            writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[1].dstSet = m_computeDescriptorSet;
            writes[1].dstBinding = 1;
            writes[1].dstArrayElement = 0;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[1].pBufferInfo = &outputInfo;
            vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
        }

        // --- present set: binding 0 the SAME output buffer, read-only in the fragment stage ---
        {
            VkDescriptorSetLayoutBinding binding{};
            binding.binding = 0;
            binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            binding.descriptorCount = 1;
            binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // gOutput is only read in PSMain
            VkDescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            layoutInfo.bindingCount = 1;
            layoutInfo.pBindings = &binding;
            VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_presentSetLayout));

            VkDescriptorPoolSize poolSize{};
            poolSize.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            poolSize.descriptorCount = 1;
            VkDescriptorPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &poolSize;
            VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_presentDescriptorPool));

            VkDescriptorSetAllocateInfo setAlloc{};
            setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            setAlloc.descriptorPool = m_presentDescriptorPool;
            setAlloc.descriptorSetCount = 1;
            setAlloc.pSetLayouts = &m_presentSetLayout;
            VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_presentDescriptorSet));

            VkDescriptorBufferInfo outputInfo{};
            outputInfo.buffer = m_outputBuffer;
            outputInfo.offset = 0;
            outputInfo.range = VK_WHOLE_SIZE;

            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = m_presentDescriptorSet;
            write.dstBinding = 0;
            write.dstArrayElement = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write.pBufferInfo = &outputInfo;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }
    }

    // =======================================================================
    // 3. Compute pipeline (compute_readback.cs.spv) + present pipeline (fullscreen triangle)
    //    Compute pipeline layout = D3D12 compute root signature:
    //      set 0 (two read/write storage buffers) + one 16-byte push constant range, COMPUTE stage.
    //    Present pipeline layout = D3D12 present root signature:
    //      set 0 (one read-only storage buffer, fragment stage), NO push constants.
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        auto makeShaderModule = [device](const std::vector<std::uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
            return module;
        };

        // -------- compute pipeline --------
        {
            const auto csCode = common::LoadBinaryFile(SHADER_DIR "/compute_readback.cs.spv");
            VkShaderModule cs = makeShaderModule(csCode);

            // Pipeline layout = D3D12 compute root signature: descriptor set 0 (input + output
            // storage buffers) + one push constant range (ReadbackParams, 16 B, compute stage).
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(ReadbackParams);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_computeSetLayout;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_computePipelineLayout));

            VkComputePipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            info.stage.module = cs;
            info.stage.pName = "main";
            info.layout = m_computePipelineLayout;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_computePipeline));

            vkDestroyShaderModule(device, cs, nullptr);
        }

        // -------- present pipeline (fullscreen triangle reading the output storage buffer) --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/compute_readback_present.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/compute_readback_present.ps.spv");
            VkShaderModule vs = makeShaderModule(vsCode);
            VkShaderModule ps = makeShaderModule(psCode);

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps;
            stages[1].pName = "main";

            // EMPTY vertex input: VSMain turns SV_VertexID (gl_VertexIndex) 0..2 into a fullscreen
            // triangle (D3D12: InputLayout = {nullptr, 0}, DrawInstanced(3, 1, 0, 0)).
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
            inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            inputAssembly.primitiveRestartEnable = VK_FALSE;

            // Negative-height viewport: the Y flip that makes the fullscreen triangle land the same
            // way as D3D12's DrawInstanced(3,1,0,0) (same convention as compute_shader/render_to_texture).
            VkViewport viewport{};
            viewport.x = 0.0f;
            viewport.y = static_cast<float>(extent.height);
            viewport.width = static_cast<float>(extent.width);
            viewport.height = -static_cast<float>(extent.height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            VkRect2D scissor{};
            scissor.offset = {0, 0};
            scissor.extent = extent;
            VkPipelineViewportStateCreateInfo viewportState{};
            viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewportState.viewportCount = 1;
            viewportState.pViewports = &viewport;
            viewportState.scissorCount = 1;
            viewportState.pScissors = &scissor;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE; // fullscreen triangle: always cover the viewport
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo multisample{};
            multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            multisample.sampleShadingEnable = VK_FALSE;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_FALSE;
            depthStencil.depthWriteEnable = VK_FALSE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            VkPipelineColorBlendAttachmentState blendAttachment{};
            blendAttachment.blendEnable = VK_FALSE;
            blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = 1;
            blend.pAttachments = &blendAttachment;

            // Present pipeline layout = D3D12 present root signature: set 0 (one storage buffer,
            // fragment stage), NO push constants.
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_presentSetLayout;
            layoutInfo.pushConstantRangeCount = 0;
            layoutInfo.pPushConstantRanges = nullptr;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_presentPipelineLayout));

            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &vertexInput;
            info.pInputAssemblyState = &inputAssembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depthStencil;
            info.pColorBlendState = &blend;
            info.layout = m_presentPipelineLayout;
            // VkContext's own render pass: color attachment = swap chain format, loadOp CLEAR,
            // finalLayout PRESENT_SRC_KHR (D3D12: the back-buffer RTV, depth off, no DSV).
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_presentPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("[ComputeReadback] VkPipelines created (compute: compute_readback.cs.spv + 16B push constants + set 0 b0 input / b1 output STORAGE_BUFFER; present: compute_readback_present VS/PS, CULL NONE, depth off; 32x32 cells = %u elements)",
                 kElementCount);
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

        for (uint32_t i = 0; i < kElementCount; ++i) {
            const common::ReadbackElement expected = common::ComputeReadbackExpected(m_inputData[i]);
            bool elementMatches = true;
            for (uint32_t channel = 0; channel < 4; ++channel) {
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

        (void)m_expectFailure;
    }

    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits,
                                   VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) != 0 &&
                (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("ComputeBufferReadbackResources: no memory type satisfies the requested buffer properties");
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    // Three buffers: input (host-visible), compute output (device-local), readback staging (host-visible).
    VkBuffer m_inputBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_inputMemory = VK_NULL_HANDLE;
    VkBuffer m_outputBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_outputMemory = VK_NULL_HANDLE;
    VkBuffer m_readbackBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_readbackMemory = VK_NULL_HANDLE;

    // Descriptor sets: compute (input + output) and present (output only).
    VkDescriptorSetLayout m_computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_computeDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_computeDescriptorSet = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_presentSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_presentDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_presentDescriptorSet = VK_NULL_HANDLE;

    // Compute pipeline + present pipeline.
    VkPipelineLayout m_computePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_computePipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;

    std::vector<common::ReadbackElement> m_inputData;

    bool m_validated = false;
    bool m_expectFailure = false;
    bool m_exitOk = true;
};

} // namespace demo