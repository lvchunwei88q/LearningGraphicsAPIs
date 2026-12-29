// ---------------------------------------------------------------------------
// [GPU Timing] Vulkan resources - creation and one-time setup
//
// The demo reuses depth_test's rotating cube unchanged (REUSE_SHADER_SET depth_test, so
// shaders/depth_test.vs.spv / depth_test.ps.spv are loaded straight from SHADER_DIR and no new
// HLSL is compiled). What this example adds is GPU timestamp measurement:
//
//   1. Query pool : VkQueryPool with VK_QUERY_TYPE_TIMESTAMP and 2 queries per frame
//                   [0] = frame begin, [1] = frame end. Created by CreateTimestampQuery().
//   2. Reset      : vkCmdResetQueryPool(cmd, pool, 0, 2) at the top of every command buffer
//                   (outside the render pass). Unlike D3D12, where ResolveQueryData resets the
//                   resolved slots implicitly, Vulkan needs an explicit reset before a slot is
//                   written again.
//   3. Markers    : vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, 0) as the
//                   first command of the frame and vkCmdWriteTimestamp(cmd,
//                   VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, 1) after vkCmdEndRenderPass.
//                   The GPU writes its 64-bit timestamp counter into the query when the command
//                   reaches that pipeline stage.
//   4. Read back  : after Context::EndFrame() submits + presents, the demo calls
//                   Context::WaitIdle() (vkDeviceWaitIdle) so the timestamps have been written,
//                   then vkGetQueryPoolResults(..., VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
//                   copies both 64-bit values into host memory.
//   5. Convert    : ms = ticks * timestampPeriod / 1e6, where timestampPeriod comes from
//                   VkPhysicalDeviceProperties::limits.timestampPeriod and is measured in
//                   nanoseconds per tick. ticks = end - begin (masked to timestampValidBits when
//                   the queue family reports fewer than 64 valid bits, so a counter wrap does not
//                   produce a huge bogus duration).
//
// D3D12 <-> Vulkan mapping (the D3D12 twin lives in source/gpu_timing/d3d12/):
//   D3D12_QUERY_HEAP_TYPE_TIMESTAMP + EndQuery(TIMESTAMP, i)
//                                       <-> VkQueryPool(VK_QUERY_TYPE_TIMESTAMP) + vkCmdWriteTimestamp
//   ResolveQueryData(heap, TIMESTAMP, first, count, readbackBuffer, offset) + Map
//                                       <-> vkGetQueryPoolResults(..., VK_QUERY_RESULT_64_BIT |
//                                           VK_QUERY_RESULT_WAIT_BIT) after WaitIdle()
//                                           (vkCmdCopyQueryPoolResults into a host-visible buffer
//                                           is the in-command-buffer alternative)
//   (ResolveQueryData resets the slots) <-> vkCmdResetQueryPool before the writes
//   queue->GetTimestampFrequency() (ticks/s)
//                                       <-> limits.timestampPeriod (ns/tick) + timestampValidBits
//   WaitForGpu() + Map/Unmap            <-> WaitIdle() (vkDeviceWaitIdle) + vkGetQueryPoolResults
//
// The rendered frame is depth_test's rotating cube unchanged: same 8 vertices / 36 indices
// (common::VertexPC), same mvp, same PSO (cull BACK, front CCW, depth LESS + write ALL,
// D32_SFLOAT), same 64-byte push constant block {mvp}, same shaders/depth_test.hlsl. That keeps
// --screenshot / --self-test on the same scene as the D3D12 twin; this demo is about the timing
// mechanism, not about new pixels.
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

// Push constant block: must match `ConstantBuffer<TransformData> Transform : register(b0)` in
// shaders/depth_test.hlsl, 64 bytes. D3D12 passes the same 64 bytes as root constants.
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

// Owns every GPU object the gpu_timing demo needs: the depth_test cube pass (render pass,
// framebuffers, depth image, vertex/index buffers, pipeline layout + pipeline) plus the
// timestamp query pool. GpuTimingDemo.h owns the per-frame recording and the TIMING output.
class GpuTimingResources {
public:
    // Query indices inside the timestamp pool: one pair per frame, reset every frame before the
    // two vkCmdWriteTimestamp calls record into them again.
    static constexpr std::uint32_t kQueryFrameBegin = 0;
    static constexpr std::uint32_t kQueryFrameEnd = 1;
    static constexpr std::uint32_t kQueryCount = 2;

    // Vulkan spells the 32-bit float depth format VK_FORMAT_D32_SFLOAT (D3D12: DXGI_FORMAT_D32_FLOAT).
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr std::uint32_t kIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    void Init(vk::Context& context) {
        m_context = &context;

        // The order follows the resource dependencies:
        //   render pass -> (swap chain views + depth view) -> framebuffers -> geometry -> pipeline -> query pool.
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreatePipeline();
        CreateTimestampQuery();
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown() {
        if (m_context == nullptr) {
            return;
        }
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            m_context = nullptr;
            return;
        }

        // Destruction is the exact reverse of creation: the pipeline references the pipeline layout
        // and the render pass; framebuffers reference the image views; buffers free their memory.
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
        // Our swap chain image views must die before the swap chain they wrap (Context::Shutdown).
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

    // ---- Pass-through accessors for GpuTimingDemo.h (the API stays visible as-is) ----
    VkRenderPass RenderPass() const { return m_renderPass; }
    VkFramebuffer Framebuffer(std::uint32_t imageIndex) const { return m_framebuffers[imageIndex]; }
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }
    VkPipeline Pipeline() const { return m_pipeline; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // ---- timestamp query recording (see the file header for the 5-step sequence) ----

    // Clears both query slots at the top of the command buffer. Must be called OUTSIDE a render
    // pass and BEFORE the two vkCmdWriteTimestamp calls; without it validation reports a query
    // that was not reset before being written, and a stale previous-frame value could be read.
    void RecordFrameReset(VkCommandBuffer cmd) const {
        vkCmdResetQueryPool(cmd, m_queryPool, 0, kQueryCount);
    }

    // Frame start: GPU writes timestamp[kQueryFrameBegin] when the top of the pipeline is reached.
    // Must be the first command of the frame so the measured range covers the whole pass.
    void RecordFrameBegin(VkCommandBuffer cmd) const {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queryPool, kQueryFrameBegin);
    }

    // Frame end: GPU writes timestamp[kQueryFrameEnd] after every earlier command (the whole
    // render pass) has completed at the bottom of the pipeline.
    void RecordFrameEnd(VkCommandBuffer cmd) const {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queryPool, kQueryFrameEnd);
    }

    // ms = ticks * timestampPeriod / 1e6, where timestampPeriod is nanoseconds per GPU tick.
    // Call only after the frame has completed and the device is idle (Context::WaitIdle()):
    // those calls are what make the timestamps visible to vkGetQueryPoolResults below.
    double ReadFrameMilliseconds() const {
        std::uint64_t timestamps[kQueryCount] = {0, 0};
        // VK_QUERY_RESULT_WAIT_BIT blocks until any unfinished query has written its value; with
        // the device already idle it returns immediately. VK_QUERY_RESULT_64_BIT asks for full
        // 64-bit tick counts instead of the default 32-bit truncated values.
        VK_CHECK(vkGetQueryPoolResults(m_context->Device(), m_queryPool, 0, kQueryCount,
                                       sizeof(timestamps), timestamps, sizeof(std::uint64_t),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));

        const std::uint64_t begin = timestamps[kQueryFrameBegin];
        const std::uint64_t end = timestamps[kQueryFrameEnd];

        // A queue family may implement fewer than 64 valid timestamp bits (timestampValidBits):
        // the upper bits are undefined, so mask the difference to those bits before converting.
        // Without the mask a counter wrap (or garbage upper bits) produces a meaningless ms value.
        std::uint64_t ticks = end - begin;
        if (m_timestampValidBits < 64) {
            const std::uint64_t mask = (std::uint64_t{1} << m_timestampValidBits) - 1;
            ticks &= mask;
        }
        return static_cast<double>(ticks) * static_cast<double>(m_timestampPeriodNs) * 1.0e-6;
    }

    // Exposed for the log line and the docs page: ns per tick and number of valid timestamp bits.
    float TimestampPeriodNs() const { return m_timestampPeriodNs; }
    std::uint32_t TimestampValidBits() const { return m_timestampValidBits; }

private:
    // =======================================================================
    // 1. Render pass with TWO attachments: color (swap chain) + depth (D32_FLOAT).
    //    Same depth_test pass: the cube needs a depth buffer so the hidden faces are rejected.
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        // Attachment 0: the swap chain image the result is presented from.
        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // ClearRenderTargetView
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE; // must keep the color for presentation
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        // Attachment 1: the depth buffer. loadOp CLEAR writes 1.0 (farthest) into every texel just
        // like ClearDepthStencilView; storeOp DONT_CARE lets the driver discard it after the pass.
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

        // "External -> subpass 0" dependency: the color write happens at COLOR_ATTACHMENT_OUTPUT,
        // depth tests/writes at EARLY/LATE_FRAGMENT_TESTS.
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
    // 2. Color image views: one per swap chain image, for our depth-enabled render pass.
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
    // 3. Depth buffer: VkImage (D32_SFLOAT) + VkImageView (aspect = DEPTH).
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

        // Depth memory lives in DEVICE_LOCAL memory (the GPU's own VRAM).
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        // A depth image may only be viewed through VK_IMAGE_ASPECT_DEPTH_BIT.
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
    // 4. Framebuffers: one per swap chain image, each binding {color view, depth view}.
    //    The attachment order MUST match the render pass attachment indices.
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
    // 5. Geometry buffers: 8 vertices (24 bytes each) + 36 uint16 indices (72 bytes).
    //    Both are tiny and never change, so they are host-visible + coherent: the CPU writes once
    //    and the GPU reads them directly (D3D12: upload heap with initial state GENERIC_READ).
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
    // 6. Pipeline layout (push constants) + VkPipeline (= PSO), identical to depth_test:
    //    vertex input from common::VertexPC, triangle list, negative-height viewport, back-face
    //    culling with COUNTER_CLOCKWISE front faces, D32_SFLOAT depth test LESS + write.
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        // Same shared shader pair as depth_test (REUSE_SHADER_SET depth_test, no new HLSL).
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

        // 6.1 Vertex input: binding 0 stride 24 bytes (VertexPC: float3 position + float3 color),
        //     attributes location 0 = POSITION, location 1 = COLOR.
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

        // 6.2 Viewport with NEGATIVE height: the idiomatic Vulkan Y flip so both APIs show the same
        //     cube pose; see depth_test for the full winding reasoning.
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

        // 6.3 Rasterization: back-face culling matching D3D12's FrontCounterClockwise = TRUE +
        //     CullMode = BACK (the negative-height viewport does not turn front faces into back faces).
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

        // 6.4 Depth test LESS + write (same as D3D12's DepthEnable = TRUE, DepthWriteMask = ALL,
        //     DepthFunc = LESS); stencil unused.
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;

        // 6.5 Blending: none, just overwrite (single opaque cube).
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

        // 6.6 Pipeline layout = D3D12 root signature: one push constant range covering Transform (b0),
        //     64 bytes, read by the vertex shader only (D3D12: SetGraphicsRoot32BitConstants).
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 6.7 Assemble VkPipeline (= PSO) against our depth-enabled render pass.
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
    // 7. Timestamp query pool + device limits used for the tick -> ms conversion.
    //    D3D12 counterpart: CreateQueryHeap(D3D12_QUERY_HEAP_TYPE_TIMESTAMP) +
    //    queue->GetTimestampFrequency(); Vulkan instead derives the unit from physical-device
    //    limits (timestampPeriod in ns/tick) and the queue family's timestampValidBits.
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

        // A queue family with timestampValidBits == 0 cannot write timestamps at all; fail loudly
        // instead of printing bogus zero/NaN durations later.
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
    // Small helpers (same as depth_test)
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

    // Cube data copied verbatim from the D3D12 twin / depth_test (frozen contract): 8 corners in
    // [-1, 1]^3 with RGB derived from position, and 36 uint16 indices wound CCW seen from outside.
    static inline const common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.0f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews; // one view per swap chain image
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
    float m_timestampPeriodNs = 0.0f;      // ns per GPU tick, from limits.timestampPeriod
    std::uint32_t m_timestampValidBits = 0; // valid low bits per timestamp, from the queue family
};

} // namespace demo