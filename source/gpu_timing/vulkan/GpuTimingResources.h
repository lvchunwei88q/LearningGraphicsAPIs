// ---------------------------------------------------------------------------
// [GPU Timing] Vulkan 资源 - 创建与一次性初始化
//
// 本 demo 原样复用 depth_test 的旋转立方体（REUSE_SHADER_SET depth_test，所以
// shaders/depth_test.vs.spv / depth_test.ps.spv 直接从 SHADER_DIR 加载，不编译新的
// HLSL）。本示例新增的是 GPU 时间戳测量：
//
//   1. 查询池 : VkQueryPool，类型 VK_QUERY_TYPE_TIMESTAMP，每帧 2 个查询
//                   [0] = 帧开始，[1] = 帧结束。由 CreateTimestampQuery() 创建。
//   2. 重置   : 每个命令缓冲开头（render pass 之外）调用 vkCmdResetQueryPool(cmd, pool, 0, 2)。
//                   D3D12 里 ResolveQueryData 会隐式重置被解析的槽位，Vulkan 不同，
//                   槽位再次写入之前必须显式重置。
//   3. 标记   : vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, 0)
//                   作为本帧第一条命令；vkCmdWriteTimestamp(cmd,
//                   VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, 1) 放在 vkCmdEndRenderPass 之后。
//                   当命令执行到该管线阶段时，GPU 把 64 位时间戳计数器写入查询。
//   4. 回读   : Context::EndFrame() 提交 + 呈现之后，demo 调用 Context::WaitIdle()
//                   （vkDeviceWaitIdle）确保时间戳已经写入，然后
//                   vkGetQueryPoolResults(..., VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
//                   把两个 64 位值拷回主机内存。
//   5. 换算   : ms = ticks * timestampPeriod / 1e6，其中 timestampPeriod 来自
//                   VkPhysicalDeviceProperties::limits.timestampPeriod，单位是
//                   每 tick 纳秒数。ticks = end - begin（当队列族报告的有效位少于 64 位时
//                   按 timestampValidBits 掩码，避免计数器回绕产生巨大的
//                   错误时长）。
//
// D3D12 <-> Vulkan 映射（D3D12 孪生实现在 source/gpu_timing/d3d12/）：
//   D3D12_QUERY_HEAP_TYPE_TIMESTAMP + EndQuery(TIMESTAMP, i)
//                                       <-> VkQueryPool(VK_QUERY_TYPE_TIMESTAMP) + vkCmdWriteTimestamp
//   ResolveQueryData(heap, TIMESTAMP, first, count, readbackBuffer, offset) + Map
//                                       <-> WaitIdle() 之后的 vkGetQueryPoolResults(..., VK_QUERY_RESULT_64_BIT |
//                                           VK_QUERY_RESULT_WAIT_BIT)
//                                           （命令缓冲内的替代路径：vkCmdCopyQueryPoolResults
//                                           拷到 host-visible 缓冲）
//   （ResolveQueryData 会重置槽位）    <-> 写入之前执行 vkCmdResetQueryPool
//   queue->GetTimestampFrequency()（ticks/s）
//                                       <-> limits.timestampPeriod（ns/tick）+ timestampValidBits
//   WaitForGpu() + Map/Unmap            <-> WaitIdle()（vkDeviceWaitIdle）+ vkGetQueryPoolResults
//
// 渲染帧是未修改的 depth_test 旋转立方体：相同的 8 顶点 / 36 索引
//（common::VertexPC）、相同的 mvp、相同的 PSO（背面剔除 BACK、正面 CCW、深度 LESS + 写 ALL、
// D32_SFLOAT）、相同的 64 字节 push constant 块 {mvp}、相同的 shaders/depth_test.hlsl。
// 这保证 --screenshot / --self-test 与 D3D12 孪生实现处于同一场景；本 demo 的重点是计时
// 机制，而不是新像素。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "Vertex.h"

namespace demo {

// Push constant 块：必须与 shaders/depth_test.hlsl 中的
// `ConstantBuffer<TransformData> Transform : register(b0)` 匹配，共 64 字节。
// D3D12 把相同的 64 字节作为 root constants 传入。
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

// 持有 gpu_timing demo 需要的所有 GPU 对象：depth_test 立方体 pass（render pass、
// framebuffer、深度图像、顶点/索引缓冲、管线布局 + 管线）以及时间戳查询池。
// GpuTimingDemo.h 持有逐帧录制与 TIMING 输出。
class GpuTimingResources {
public:
    // 时间戳查询池里的查询索引：每帧一对，每帧在两次 vkCmdWriteTimestamp
    // 重新记录之前先重置。
    static constexpr std::uint32_t kQueryFrameBegin = 0;
    static constexpr std::uint32_t kQueryFrameEnd = 1;
    static constexpr std::uint32_t kQueryCount = 2;

    // Vulkan 把 32 位浮点深度格式写作 VK_FORMAT_D32_SFLOAT（D3D12：DXGI_FORMAT_D32_FLOAT）。
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr std::uint32_t kIndexCount = 36; // 6 个面 * 2 个三角形 * 3 个索引

    void Init(vk::Context& context) {
        m_context = &context;

        // 顺序遵循资源依赖：
        //   render pass ->（交换链视图 + 深度视图）-> framebuffer -> 几何体 -> 管线 -> 查询池。
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreatePipeline();
        CreateTimestampQuery();
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；context 本身随后由 runner 关闭。
    void Shutdown() {
        if (m_context == nullptr) {
            return;
        }
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            m_context = nullptr;
            return;
        }

        // 销毁顺序与创建完全相反：管线引用管线布局和 render pass；framebuffer
        // 引用图像视图；缓冲释放各自的内存。
        if (m_queryPool) vkDestroyQueryPool(device, m_queryPool, nullptr);
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        for (VkFramebuffer framebuffer : m_framebuffers) {
            if (framebuffer) vkDestroyFramebuffer(device, framebuffer, nullptr);
        }
        if (m_depthView) vkDestroyImageView(device, m_depthView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);
        // 我们创建的交换链图像视图必须先于它们包装的交换链销毁（Context::Shutdown）。
        for (VkImageView view : m_colorViews) {
            if (view) vkDestroyImageView(device, view, nullptr);
        }
        if (m_renderPass) vkDestroyRenderPass(device, m_renderPass, nullptr);

        m_queryPool = VK_NULL_HANDLE;
        m_pipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_framebuffers.clear();
        m_depthView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        m_colorViews.clear();
        m_renderPass = VK_NULL_HANDLE;
        m_context = nullptr;
    }

    // ---- 供 GpuTimingDemo.h 透传的访问器（API 保持原样可见） ----
    VkRenderPass RenderPass() const { return m_renderPass; }
    VkFramebuffer Framebuffer(std::uint32_t imageIndex) const { return m_framebuffers[imageIndex]; }
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }
    VkPipeline Pipeline() const { return m_pipeline; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // ---- 时间戳查询录制（五步顺序见文件头） ----

    // 在命令缓冲开头清空两个查询槽位。必须在 render pass 之外、且在两次
    // vkCmdWriteTimestamp 之前调用；否则 validation 会报查询在写入前未重置，
    // 还可能读到上一帧的陈旧值。
    void RecordFrameReset(VkCommandBuffer cmd) const {
        vkCmdResetQueryPool(cmd, m_queryPool, 0, kQueryCount);
    }

    // 帧开始：管线顶部到达时，GPU 写入 timestamp[kQueryFrameBegin]。
    // 必须是本帧的第一条命令，这样测量范围才覆盖整个 pass。
    void RecordFrameBegin(VkCommandBuffer cmd) const {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queryPool, kQueryFrameBegin);
    }

    // 帧结束：所有更早的命令（整个 render pass）在管线底部完成之后，
    // GPU 写入 timestamp[kQueryFrameEnd]。
    void RecordFrameEnd(VkCommandBuffer cmd) const {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queryPool, kQueryFrameEnd);
    }

    // ms = ticks * timestampPeriod / 1e6，其中 timestampPeriod 是每 GPU tick 的纳秒数。
    // 只能在帧完成且设备空闲之后调用（Context::WaitIdle()）：
    // 正是这些调用让下面的 vkGetQueryPoolResults 能看到时间戳。
    double ReadFrameMilliseconds() const {
        std::uint64_t timestamps[kQueryCount] = {0, 0};
        // VK_QUERY_RESULT_WAIT_BIT 会阻塞直到所有未完成的查询写入值；设备
        // 已经空闲时它会立即返回。VK_QUERY_RESULT_64_BIT 要求返回完整的
        // 64 位 tick 计数，而不是默认的 32 位截断值。
        VK_CHECK(vkGetQueryPoolResults(m_context->Device(), m_queryPool, 0, kQueryCount,
                                       sizeof(timestamps), timestamps, sizeof(std::uint64_t),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));

        const std::uint64_t begin = timestamps[kQueryFrameBegin];
        const std::uint64_t end = timestamps[kQueryFrameEnd];

        // 某些队列族实现的有效时间戳位数少于 64（timestampValidBits）：
        // 高位未定义，所以换算前先把差值按这些有效位掩码。
        // 不掩码的话，计数器回绕（或高位垃圾）会产生毫无意义的 ms 值。
        std::uint64_t ticks = end - begin;
        if (m_timestampValidBits < 64) {
            const std::uint64_t mask = (std::uint64_t{1} << m_timestampValidBits) - 1;
            ticks &= mask;
        }
        return static_cast<double>(ticks) * static_cast<double>(m_timestampPeriodNs) * 1.0e-6;
    }

    // 暴露给日志行和文档页：每 tick 纳秒数与有效时间戳位数。
    float TimestampPeriodNs() const { return m_timestampPeriodNs; }
    std::uint32_t TimestampValidBits() const { return m_timestampValidBits; }

private:
    // =======================================================================
    // 1. 带两个附件的 render pass：颜色（交换链）+ 深度（D32_FLOAT）。
    //    与 depth_test 的 pass 相同：立方体需要深度缓冲来剔除隐藏面。
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        // 附件 0：最终呈现用的交换链图像。
        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // 对应 ClearRenderTargetView
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE; // 必须保留颜色用于呈现
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        // 附件 1：深度缓冲。loadOp CLEAR 像 ClearDepthStencilView 一样把每个 texel
        // 写成 1.0（最远）；storeOp DONT_CARE 让驱动在 pass 结束后丢弃它。
        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // "External -> subpass 0" 依赖：颜色写入发生在 COLOR_ATTACHMENT_OUTPUT，
        // 深度测试/写入发生在 EARLY/LATE_FRAGMENT_TESTS。
        VkSubpassDependency dependency{};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        dependency.srcAccessMask = 0;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        const VkAttachmentDescription attachments[2] = {color, depth};
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 2;
        info.pAttachments = attachments;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 1;
        info.pDependencies = &dependency;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_renderPass));
    }

    // =======================================================================
    // 2. 颜色图像视图：每张交换链图像一个，供我们带深度的 render pass 使用。
    // =======================================================================
    void CreateColorImageViews() {
        VkDevice device = m_context->Device();
        uint32_t count = 0;
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, nullptr));
        std::vector<VkImage> images(count);
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, images.data()));

        m_colorViews.resize(images.size(), VK_NULL_HANDLE);
        for (size_t i = 0; i < images.size(); ++i) {
            VkImageViewCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            info.image = images[i];
            info.viewType = VK_IMAGE_VIEW_TYPE_2D;
            info.format = m_context->SwapChainFormat();
            info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            info.subresourceRange.baseMipLevel = 0;
            info.subresourceRange.levelCount = 1;
            info.subresourceRange.baseArrayLayer = 0;
            info.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &info, nullptr, &m_colorViews[i]));
        }
    }

    // =======================================================================
    // 3. 深度缓冲：VkImage（D32_SFLOAT）+ VkImageView（aspect = DEPTH）。
    // =======================================================================
    void CreateDepthResources() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kDepthFormat;
        imageInfo.extent = {extent.width, extent.height, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_depthImage));

        // 深度内存放在 DEVICE_LOCAL 内存（GPU 自己的显存）。
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        // 深度图像只能通过 VK_IMAGE_ASPECT_DEPTH_BIT 创建视图。
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_depthImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = kDepthFormat;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &m_depthView));
    }

    // =======================================================================
    // 4. Framebuffer：每张交换链图像一个，各自绑定 {颜色视图, 深度视图}。
    //    附件顺序必须与 render pass 的附件索引一致。
    // =======================================================================
    void CreateFramebuffers() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        m_framebuffers.resize(m_colorViews.size(), VK_NULL_HANDLE);
        for (size_t i = 0; i < m_colorViews.size(); ++i) {
            const VkImageView attachments[2] = {m_colorViews[i], m_depthView};
            VkFramebufferCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            info.renderPass = m_renderPass;
            info.attachmentCount = 2;
            info.pAttachments = attachments;
            info.width = extent.width;
            info.height = extent.height;
            info.layers = 1;
            VK_CHECK(vkCreateFramebuffer(device, &info, nullptr, &m_framebuffers[i]));
        }
    }

    // =======================================================================
    // 5. 几何缓冲：8 个顶点（每个 24 字节）+ 36 个 uint16 索引（72 字节）。
    //    两者都很小且从不改变，所以放在 host-visible + coherent 内存：CPU 写一次，
    //    GPU 直接读取（D3D12：初始状态 GENERIC_READ 的 upload 堆）。
    // =======================================================================
    void CreateGeometryBuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        void* vertexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_vertexBuffer, m_vertexMemory, &vertexMapped);
        std::memcpy(vertexMapped, kCubeVertices, sizeof(kCubeVertices));
        vkUnmapMemory(device, m_vertexMemory);

        void* indexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeIndices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         m_indexBuffer, m_indexMemory, &indexMapped);
        std::memcpy(indexMapped, kCubeIndices, sizeof(kCubeIndices));
        vkUnmapMemory(device, m_indexMemory);
    }

    // =======================================================================
    // 6. 管线布局（push constants）+ VkPipeline（= PSO），与 depth_test 完全相同：
    //    顶点输入来自 common::VertexPC，三角形列表，负高度 viewport，背面剔除
    //    且正面为 COUNTER_CLOCKWISE，D32_SFLOAT 深度测试 LESS + 写入。
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        // 与 depth_test 相同的共享着色器对（REUSE_SHADER_SET depth_test，没有新 HLSL）。
        const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.spv");
        const auto psCode = common::LoadBinaryFile(SHADER_DIR "/depth_test.ps.spv");

        auto makeShaderModule = [device](const std::vector<uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
            return module;
        };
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

        // 6.1 顶点输入：binding 0 步长 24 字节（VertexPC：float3 位置 + float3 颜色），
        //     属性 location 0 = POSITION，location 1 = COLOR。
        const VkVertexInputBindingDescription bindingDesc = common::VertexBindingDescription(sizeof(common::VertexPC));
        const auto attrDescs = common::VertexPCAttributes();

        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &bindingDesc;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrDescs.size());
        vertexInput.pVertexAttributeDescriptions = attrDescs.data();

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 6.2 负高度 viewport：Vulkan 惯用的 Y 翻转，让两个 API 显示相同的
        //     立方体姿态；完整绕序推导见 depth_test。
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

        // 6.3 光栅化：背面剔除，与 D3D12 的 FrontCounterClockwise = TRUE +
        //     CullMode = BACK 对应（负高度 viewport 不会把正面变成背面）。
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_BACK_BIT;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        // 6.4 深度测试 LESS + 写入（与 D3D12 的 DepthEnable = TRUE、DepthWriteMask = ALL、
        //     DepthFunc = LESS 相同）；stencil 不使用。
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;

        // 6.5 混合：关闭，直接覆盖（单个不透明立方体）。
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

        // 6.6 管线布局 = D3D12 根签名：一个覆盖 Transform（b0）的 push constant 范围，
        //     64 字节，仅由顶点着色器读取（D3D12：SetGraphicsRoot32BitConstants）。
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 6.7 针对我们带深度的 render pass 组装 VkPipeline（= PSO）。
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
        info.layout = m_pipelineLayout;
        info.renderPass = m_renderPass;
        info.subpass = 0;
        info.basePipelineHandle = VK_NULL_HANDLE;
        info.basePipelineIndex = -1;

        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
        LOG_INFO("VkPipeline created (depth_test cube: D32_SFLOAT, LESS, back-face culling)");

        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // 7. 时间戳查询池 + 用于 tick -> ms 换算的设备限制。
    //    D3D12 对应实现：CreateQueryHeap(D3D12_QUERY_HEAP_TYPE_TIMESTAMP) +
    //    queue->GetTimestampFrequency()；Vulkan 则从物理设备限制推导单位
    //（timestampPeriod，单位 ns/tick）以及队列族的 timestampValidBits。
    // =======================================================================
    void CreateTimestampQuery() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        m_timestampPeriodNs = properties.limits.timestampPeriod;

        uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families.data());
        const uint32_t family = m_context->GraphicsQueueFamily();
        m_timestampValidBits = families[family].timestampValidBits;

        // timestampValidBits == 0 的队列族完全不能写时间戳；直接大声失败，
        // 而不是稍后打印虚假的零/NaN 时长。
        if (m_timestampValidBits == 0 || m_timestampPeriodNs <= 0.0f) {
            throw std::runtime_error("[gpu_timing] Vulkan: graphics queue family does not support timestamp queries (timestampValidBits=0 or timestampPeriod=0)");
        }

        VkQueryPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = kQueryCount;
        VK_CHECK(vkCreateQueryPool(device, &info, nullptr, &m_queryPool));

        LOG_INFO("[gpu_timing] timestamp query pool ready: %u queries (begin=%u, end=%u), "
                 "timestampPeriod=%.3f ns/tick, timestampValidBits=%u",
                 kQueryCount, kQueryFrameBegin, kQueryFrameEnd,
                 static_cast<double>(m_timestampPeriodNs), m_timestampValidBits);
    }

    // -----------------------------------------------------------------------
    // 小工具（与 depth_test 相同）
    // -----------------------------------------------------------------------
    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("Vulkan: no memory type satisfies the requested buffer properties");
    }

    static void CreateHostBuffer(VkDevice device, VkPhysicalDevice physical, VkDeviceSize size,
                                 VkBufferUsageFlags usage, VkBuffer& outBuffer, VkDeviceMemory& outMemory,
                                 void** outMapped) {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = size;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VK_CHECK(vkCreateBuffer(device, &info, nullptr, &outBuffer));

        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, outBuffer, &req);
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &outMemory));
        VK_CHECK(vkBindBufferMemory(device, outBuffer, outMemory, 0));
        if (outMapped) {
            VK_CHECK(vkMapMemory(device, outMemory, 0, size, 0, outMapped));
        }
    }

    // 立方体数据从 D3D12 孪生实现 / depth_test 原样拷贝（冻结契约）：[-1, 1]^3 里的 8 个
    // 角点，RGB 由位置推导；36 个 uint16 索引，从外侧看按 CCW 绕序。
    static inline const common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0：后-下-左
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1：后-下-右
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2：后-上-右
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3：后-上-左
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4：前-下-左
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5：前-下-右
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6：前-上-右
        {{-1.0f,  1.0f,  1.00f}, {0.25f, 1.00f, 1.00f}}, // 7：前-上-左
    };

    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z 面
        1, 0, 3, 1, 3, 2, // -Z 面
        1, 2, 6, 1, 6, 5, // +X 面
        0, 4, 7, 0, 7, 3, // -X 面
        3, 7, 6, 3, 6, 2, // +Y 面
        0, 1, 5, 0, 5, 4, // -Y 面
    };

    vk::Context* m_context = nullptr; // 由 DemoRunner 持有（生命周期长于 demo）

    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews; // 每张交换链图像一个视图
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_framebuffers;

    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;

    VkQueryPool m_queryPool = VK_NULL_HANDLE;
    float m_timestampPeriodNs = 0.0f;      // 每 GPU tick 纳秒数，来自 limits.timestampPeriod
    std::uint32_t m_timestampValidBits = 0; // 每个时间戳的有效低位，来自队列族
};

} // namespace demo