// ---------------------------------------------------------------------------
// [计算缓冲回读] Vulkan 资源 —— 缓冲、描述符集、管线，
// 以及一次性的计算 + 拷贝 + fence + 映射 + 数值校验
//
// D3D12 侧（d3d12/ComputeBufferReadbackResources.h）的 Vulkan 孪生版本。重点在于
// GPU -> CPU 的往返，而不是画面：
//   1. CPU 在 HOST_VISIBLE | HOST_COHERENT 内存里填一份确定性的输入缓冲
//      （1024 个元素，每个 16 字节 = 16384 B；D3D12：UPLOAD 堆）。
//   2. compute 着色器 compute_readback.cs.spv（入口 "main"，[numthreads(64,1,1)]，
//      vkCmdDispatch(2,1,1)）：每个线程处理 8 个元素；out = in * 2 + float4(1,2,3,4)。
//      输入是 set 0 binding 0（只读存储缓冲），输出是 set 0 binding 1（读写存储缓冲），
//      位于 DEVICE_LOCAL 内存（D3D12：DEFAULT 堆的 UAV 缓冲）。
//      16 字节的 ReadbackParams 块通过 vkCmdPushConstants 传入
//      （D3D12：b0 根常量，SetComputeRoot32BitConstants(0, 4, &params, 0)）。
//   3. 缓冲内存屏障让计算写入对传输阶段可见（也对之后读取同一缓冲的片元阶段可见）；
//      vkCmdCopyBuffer 把 16384 字节的输出拷到 HOST_VISIBLE | HOST_COHERENT 的暂存缓冲
//      （D3D12：UAV 屏障 + UNORDERED_ACCESS->COPY_SOURCE + CopyBufferRegion 到 READBACK 堆）。
//   4. 这次提交给一个专用 VkFence 发信号；vkMapMemory 之前先 vkWaitForFences。
//      只有 fence 完成后，CPU 才会 memcpy 暂存字节，并把 1024 个元素逐个和
//      common::ComputeReadbackExpected() 以容差 0 比较。
//   5. 每一帧用全屏三角形（compute_readback_present.hlsl）通过呈现描述符集读取同一个输出缓冲
//      （set 0 binding 0，在片元阶段只读的存储缓冲；D3D12：第二个 SRV 描述符），
//      画出 32x32 的色块。输出缓冲在那次一次性校验之后就不再被写入，所以呈现 pass 不需要
//      逐帧屏障，只有一次 vkCmdDraw(cmd, 3, 1, 0, 0)。
//
// 下面代码里点明的 Vulkan 坑：
//   * 暂存缓冲必须是 HOST_VISIBLE（HOST_COHERENT 可以省掉显式的
//     vkInvalidateMappedMemoryRanges；非一致内存类型则要在等 fence 之后、读取之前
//     做一次失效操作，offset/size 还要对齐到 nonCoherentAtomSize）；
//   * compute -> copy 的依赖是一个 VkBufferMemoryBarrier，SHADER_WRITE ->
//     TRANSFER_READ（而不是忘了缓冲和访问掩码的裸 VkMemoryBarrier），并且两个队列族
//     都是同一个（图形）族，所以 VK_QUEUE_FAMILY_IGNORED 是合法的；
//   * dispatch 和 copy 录在同一个命令缓冲里，所以屏障的阶段掩码是
//     COMPUTE_SHADER -> TRANSFER（而不是诸如 TOP_OF_PIPE -> BOTTOM_OF_PIPE）；
//   * fence 等待必须发生在 vkMapMemory 之前；单靠 vkDeviceWaitIdle 不算对这次提交的证明，
//     正是 fence 等待让拷贝结果变得可见；
//   * 缓冲内存没有布局概念，所以这里没有图像布局转换：D3D12 里
//     UNORDERED_ACCESS -> COPY_SOURCE -> PIXEL_SHADER_RESOURCE 那套状态舞步，
//     在 Vulkan 里退化成同一个缓冲上的访问掩码。
//
// Vulkan <-> D3D12 对照：
//   StructuredBuffer<float4> 输入 SRV (t0)             <-> set 0 binding 0 STORAGE_BUFFER（只读），compute 阶段
//   RWStructuredBuffer<float4> 输出 UAV (u0)           <-> set 0 binding 1 STORAGE_BUFFER（读写），compute 阶段
//   b0 根常量 16 B                                     <-> vkCmdPushConstants(16 B, VK_SHADER_STAGE_COMPUTE_BIT)
//   [numthreads(64,1,1)] 下的 Dispatch(2, 1, 1)        <-> vkCmdDispatch(2, 1, 1)
//   UAV 屏障 + UNORDERED_ACCESS -> COPY_SOURCE         <-> VkBufferMemoryBarrier SHADER_WRITE -> TRANSFER_READ
//                                                        （同一屏障里还有 TRANSFER_READ）
//   CopyBufferRegion 到 READBACK 堆                    <-> vkCmdCopyBuffer 到 HOST_VISIBLE|HOST_COHERENT 暂存缓冲
//   Map 之前 fence Signaled/WaitForSingleObject        <-> vkMapMemory 之前 vkQueueSubmit + vkWaitForFences
//   呈现 PS 里的输出 SRV (t0)                          <-> set 0 binding 0 STORAGE_BUFFER，fragment 阶段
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
    // 必须和 shaders/compute_readback.hlsl 以及 common/DemoAssets.h 保持一致。
    static constexpr uint32_t kElementCount = common::kComputeReadbackElementCount;          // 1024
    static constexpr uint32_t kElementsPerThread = common::kComputeReadbackElementsPerThread; // 8
    static constexpr uint32_t kThreadGroupSize = common::kComputeReadbackThreadGroupSize;    // 64
    static constexpr uint32_t kElementStride = common::kComputeReadbackElementStride;        // 16 字节
    static constexpr uint32_t kBufferBytes = kElementCount * kElementStride;                 // 16384 字节
    // ceil(1024 / (64 * 8)) = 2 个工作组；对别的尺寸，着色器里有 index < elementCount 的保护。
    static constexpr uint32_t kDispatchGroups = (kElementCount + kThreadGroupSize * kElementsPerThread - 1) /
                                                (kThreadGroupSize * kElementsPerThread);

    // 必须和 shaders/compute_readback.hlsl 里的 ReadbackParams 一致：4 个 uint = 16 字节。
    // D3D12 把同一个块作为 b0 根常量传入；Vulkan 则是带 VK_SHADER_STAGE_COMPUTE_BIT 的
    // 16 字节 push constant 范围。
    struct ReadbackParams {
        uint32_t elementCount;      // 1024
        uint32_t elementsPerThread; // 8
        uint32_t breakLastElement;  // 0 = 正确；1 = 故意让最后一个元素的 X 出错（--expect-failure）
        uint32_t padding;           // 0；让这个块保持 16 字节
    };
    static_assert(sizeof(ReadbackParams) == 16, "ReadbackParams must be 16 bytes (4 push constant words)");

    void Init(vk::Context& context) {
        m_context = &context;
        m_inputData = common::GenerateComputeReadbackInput();
        CreateBuffers();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // 只跑一次计算 pass：把输出缓冲拷到主机可见的暂存缓冲，等专用 fence，映射暂存内存，
    // 把每个 float 和 CPU 参考值以容差 0 比较，并记录结果。expectFailure 会把
    // breakLastElement 置 1，让着色器省掉最后一个元素 X 通道上的最后 +1；比较必须精确抓住
    // 这处不匹配，进程必须以非零退出（负向对照绝不能看起来像 PASS）。
    void RunValidation(bool expectFailure) {
        if (m_validated) {
            return;
        }
        m_validated = true;
        m_expectFailure = expectFailure;

        VkDevice device = m_context->Device();
        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);

        // 临时命令池 + 一次性命令缓冲 + 专用 fence；等 fence 表明 GPU 用完它们之后，
        // 在函数末尾释放（D3D12：局部的分配器、命令列表和 fence；m_context 的逐帧命令缓冲/fence
        // 完全不受影响）。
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

        // ---- 录制一次性的计算 + 拷贝命令缓冲 ----
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // 主机对一致输入缓冲的写入发生在 vkQueueSubmit 之前；这条显式的
        // HOST_WRITE -> SHADER_READ 屏障记录并保证 compute 着色器能看到这份点阵
        // （跨主机/设备域的内存依赖）。
        VkBufferMemoryBarrier hostToShader{};
        hostToShader.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        hostToShader.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        hostToShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        hostToShader.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; // 主机没有队列族
        hostToShader.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; // 同一个图形队列族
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
        // Set 0：binding 0 输入（只读存储缓冲），binding 1 输出（读写存储缓冲）。
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_computePipelineLayout,
                                0, 1, &m_computeDescriptorSet, 0, nullptr);
        // 16 字节 push constants（D3D12：SetComputeRoot32BitConstants(0, 4, &params, 0)）。
        vkCmdPushConstants(cmd, m_computePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, sizeof(params), &params);

        // 每组 64x1x1 个线程，每线程 8 个元素 -> 2 组 x 64 线程 x 8 = 1024。
        vkCmdDispatch(cmd, kDispatchGroups, 1, 1);

        LOG_INFO("[ComputeReadback] Dispatch(%u, 1, 1) with [numthreads(%u, 1, 1)] x %u elements/thread = %u elements; breakLastElement=%u",
                 kDispatchGroups, kThreadGroupSize, kElementsPerThread,
                 kDispatchGroups * kThreadGroupSize * kElementsPerThread, params.breakLastElement);

        // 计算 -> 拷贝依赖（D3D12：UAV 屏障 + UNORDERED_ACCESS -> COPY_SOURCE）：
        //   * srcStage COMPUTE_SHADER / SHADER_WRITE 等待 dispatch 对存储缓冲的写入；
        //   * dstStage TRANSFER / TRANSFER_READ 让 vkCmdCopyBuffer 能看到这些写入；
        //   * dstStage FRAGMENT_SHADER / SHADER_READ 同时覆盖之后的呈现 pass，它每一帧都在
        //     片元阶段读同一个输出缓冲（这个缓冲之后不再被写，所以它不需要更多屏障）。
        // 这是一个点名输出缓冲和两个访问掩码的 VkBufferMemoryBarrier；裸的 VkMemoryBarrier
        // 会把访问类型留成隐式的，更容易写错。
        VkBufferMemoryBarrier computeToReaders{};
        computeToReaders.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        computeToReaders.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        computeToReaders.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        computeToReaders.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; // 只有图形族
        computeToReaders.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        computeToReaders.buffer = m_outputBuffer;
        computeToReaders.offset = 0;
        computeToReaders.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 1, &computeToReaders, 0, nullptr);

        // GPU 侧把整块 16384 字节的结果拷进主机可见的暂存缓冲
        // （D3D12：CopyBufferRegion 到 READBACK 堆）。没有 CPU 参与，也还没映射。
        VkBufferCopy copyRegion{};
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = kBufferBytes;
        vkCmdCopyBuffer(cmd, m_outputBuffer, m_readbackBuffer, 1, &copyRegion);

        // 传输写入 -> 主机读取：让拷贝的写入在 fence 发信号之前对主机域可见，
        // 这样 vkWaitForFences 之后的 vkMapMemory + memcpy 不会和拷贝抢跑。
        // （暂存内存是 HOST_COHERENT，所以不需要 vkInvalidateMappedMemoryRanges；
        // 如果是非一致内存类型，就必须对 [0, kBufferBytes) 做一次失效。）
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

        // 在图形队列上用专用 fence 提交。不用信号量：这次提交不碰交换链；
        // CPU 只是等这一个命令缓冲。
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, fence));

        // 映射之前先等 fence（D3D12：Map 之前 fence->SetEventOnCompletion + WaitForSingleObject）。
        // 只是在某个不相干的时间点等队列空闲并不能证明这次拷贝完成了；fence 是在 Dispatch +
        // 屏障 + vkCmdCopyBuffer 之后才发信号的。
        VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
        LOG_INFO("[ComputeReadback] GPU copy finished (VkFence signaled); mapping HOST_VISIBLE|HOST_COHERENT READBACK buffer of %u B",
                 kBufferBytes);

        // vkMapMemory 映射 [0, kBufferBytes] 返回 CPU 指针；HOST_COHERENT 意味着 CPU 读到的
        // 正是 GPU 写入的内容，不需要显式的失效调用。Unmap 也没有要刷新的范围，因为 CPU 只读
        // （D3D12：Map(readRange) / Unmap(emptyWrittenRange)）。
        std::vector<common::ReadbackElement> gpuResult(kElementCount);
        void* mapped = nullptr;
        VK_CHECK(vkMapMemory(device, m_readbackMemory, 0, kBufferBytes, 0, &mapped));
        std::memcpy(gpuResult.data(), mapped, kBufferBytes);
        vkUnmapMemory(device, m_readbackMemory);

        // 上面的 fence 等待已经证明 GPU 不再使用这个局部命令缓冲和 fence。
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr); // 同时释放 cmd

        CompareAgainstReference(gpuResult, expectFailure);
    }

    // --- 呈现 pass 的访问器（demo 每帧录制全屏绘制）---
    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_presentDescriptorSet; }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 context 由 runner 自己关闭。
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序正好和创建相反：管线引用它们的布局；管线布局引用描述符集布局；
        // 池拥有描述符集；描述符集引用缓冲；缓冲拥有它们的内存。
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
    // 1. 三个缓冲，三种内存
    // =======================================================================
    void CreateBuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        // ---- 输入：HOST_VISIBLE | HOST_COHERENT，STORAGE_BUFFER ----
        // CPU 可写的系统内存，compute 着色器把它当存储缓冲来读
        // （D3D12：UPLOAD 堆的 StructuredBuffer SRV）。
        CreateBuffer(kBufferBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     m_inputBuffer, m_inputMemory);
        void* mappedInput = nullptr;
        VK_CHECK(vkMapMemory(device, m_inputMemory, 0, kBufferBytes, 0, &mappedInput));
        std::memcpy(mappedInput, m_inputData.data(), kBufferBytes);
        // HOST_COHERENT：取消映射时会自动刷到设备；非一致内存类型则要在这里调用
        // vkFlushMappedMemoryRanges。
        vkUnmapMemory(device, m_inputMemory);

        // ---- 输出：DEVICE_LOCAL，STORAGE_BUFFER | TRANSFER_SRC ----
        // 住在显存里，既是 compute 着色器的读写存储缓冲，也是 vkCmdCopyBuffer 的源
        // （D3D12：带 ALLOW_UNORDERED_ACCESS 的 DEFAULT 堆缓冲，之后处于 COPY_SOURCE 状态，
        // 最后再作为 SRV 被读取）。
        CreateBuffer(kBufferBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, m_outputBuffer, m_outputMemory);

        // ---- 回读暂存：HOST_VISIBLE | HOST_COHERENT，TRANSFER_DST ----
        // CPU 可读的系统内存，GPU 往这里拷（D3D12：READBACK 堆，COPY_DEST）。
        // 正因为是 HOST_COHERENT，等完 fence 之后的 CPU 映射才不需要失效调用。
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
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE; // 只被一个队列族使用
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
    // 2. 描述符集（两个布局，各一个集）
    //      COMPUTE 集（m_computeSetLayout，由 compute 管线布局绑定）：
    //        binding 0: STORAGE_BUFFER  COMPUTE 阶段  （gInput,  [[vk::binding(0, 0)]]）
    //        binding 1: STORAGE_BUFFER  COMPUTE 阶段  （gOutput, [[vk::binding(1, 0)]]）
    //      PRESENT 集（m_presentSetLayout，由呈现管线布局绑定）：
    //        binding 0: STORAGE_BUFFER  FRAGMENT 阶段 （gOutput, [[vk::binding(0, 0)]]，只读）
    //    D3D12 对应物：一个着色器可见的 CBV_SRV_UAV 堆，跨越两个缓冲放三个描述符——
    //    [0] 输入 SRV（t0）、[1] 输出 UAV（u0）、[2] 输出 SRV（t0）——通过两个不同的根签名绑定。
    //    Vulkan 的描述符类型里没有 SRV/UAV 之分：两者都是 STORAGE_BUFFER，着色器能做什么由
    //    HLSL 的声明方式决定（StructuredBuffer -> 只读，RWStructuredBuffer -> 读写）。
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        // --- compute 集：binding 0 输入 + binding 1 输出，compute 阶段 ---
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

        // --- present 集：binding 0 是同一个输出缓冲，在片元阶段只读 ---
        {
            VkDescriptorSetLayoutBinding binding{};
            binding.binding = 0;
            binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            binding.descriptorCount = 1;
            binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // gOutput 只在 PSMain 里被读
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
    // 3. compute 管线（compute_readback.cs.spv）+ 呈现管线（全屏三角形）
    //    compute 管线布局 = D3D12 的 compute 根签名：
    //      set 0（两个读写存储缓冲）+ 一个 16 字节 push constant 范围，COMPUTE 阶段。
    //    呈现管线布局 = D3D12 的 present 根签名：
    //      set 0（一个只读存储缓冲，片元阶段），没有 push constants。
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

        // -------- compute 管线 --------
        {
            const auto csCode = common::LoadBinaryFile(SHADER_DIR "/compute_readback.cs.spv");
            VkShaderModule cs = makeShaderModule(csCode);

            // 管线布局 = D3D12 的 compute 根签名：描述符集 0（输入 + 输出存储缓冲）
            // + 一个 push constant 范围（ReadbackParams，16 B，compute 阶段）。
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

        // -------- 呈现管线（读取输出存储缓冲的全屏三角形）--------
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

            // 空的顶点输入：VSMain 把 SV_VertexID（gl_VertexIndex）0..2 变成一个全屏三角形
            // （D3D12：InputLayout = {nullptr, 0}，DrawInstanced(3, 1, 0, 0)）。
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

            // 负高度视口：这个 Y 翻转让全屏三角形的落点和 D3D12 的 DrawInstanced(3,1,0,0) 一致
            // （和 compute_shader/render_to_texture 用的是同一套约定）。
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
            raster.cullMode = VK_CULL_MODE_NONE; // 全屏三角形：始终覆盖视口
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

            // 呈现管线布局 = D3D12 的 present 根签名：set 0（一个存储缓冲，片元阶段），
            // 没有 push constants。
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
            // VkContext 自带的 render pass：颜色附件 = 交换链格式，loadOp CLEAR，
            // finalLayout PRESENT_SRC_KHR（D3D12：后台缓冲 RTV，关深度，不设 DSV）。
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
    // 4. 把 1024 x 4 个 float 和 CPU 参考值比较（容差 0）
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
                // 生成器让每个值都是精确的二进制小数，运算也是精确算术，所以比较是精确的
                // （容差 0.0f）。真正的失败（索引错、回读过时、漏屏障、着色器 bug）会表现为
                // 非零的 float 差值；用一个小 epsilon 反而有把它藏起来的风险。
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
            // 负向对照：--expect-failure 本该让着色器在且仅在一个地方出错
            // （最后一个元素，X 通道：少 1.0），所以检查必须发现它，进程必须非零退出。
            // 如果检查仍然说 1024/1024 匹配，那负向对照就失败了，说明测试或故障注入路径真有 bug。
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
            m_exitOk = false; // 负向对照永远非零退出（检查必须失败）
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

    vk::Context* m_context = nullptr; // 由 DemoRunner 持有（比 demo 活得更久）

    // 三个缓冲：输入（主机可见）、计算输出（设备本地）、回读暂存（主机可见）。
    VkBuffer m_inputBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_inputMemory = VK_NULL_HANDLE;
    VkBuffer m_outputBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_outputMemory = VK_NULL_HANDLE;
    VkBuffer m_readbackBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_readbackMemory = VK_NULL_HANDLE;

    // 描述符集：compute（输入 + 输出）和 present（只有输出）。
    VkDescriptorSetLayout m_computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_computeDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_computeDescriptorSet = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_presentSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_presentDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_presentDescriptorSet = VK_NULL_HANDLE;

    // compute 管线 + 呈现管线。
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