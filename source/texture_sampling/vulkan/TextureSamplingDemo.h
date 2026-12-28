// ---------------------------------------------------------------------------
// [Texture sampling] Vulkan example: a rotating textured cube (64x64 procedural RGBA8 texture,
// staging upload + vkCmdCopyBufferToImage, a sampled-image + sampler descriptor set, LINEAR+WRAP
// sampler) drawn with an MVP transform and a D32_FLOAT depth buffer.
//
// What is new compared with depth_test:
//   1. A 2D texture: VkImage (R8G8B8A8_UNORM, 64x64, one mip) + VkImageView, filled from a HOST_VISIBLE
//      staging buffer through vkCmdCopyBufferToImage on a one-shot command buffer, with the two
//      layout transitions the copy needs:
//          UNDEFINED -> TRANSFER_DST_OPTIMAL  (before the copy: layout + write-after-read hazard)
//          TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL  (after the copy: makes the writes visible to the sampler)
//      D3D12 counterpart: DEFAULT texture + GetCopyableFootprints + UPLOAD staging + CopyTextureRegion
//      + one ResourceBarrier COPY_DEST -> PIXEL_SHADER_RESOURCE.
//   2. A descriptor set (set 0) with TWO separate bindings, matching the SPIR-V dxc emits for
//      shaders/texture_sampling.hlsl (verified with spirv-dis):
//          binding 0: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  (gTexture, t0)   stage FRAGMENT
//          binding 1: VK_DESCRIPTOR_TYPE_SAMPLER        (gSampler, s0)   stage FRAGMENT
//      It is NOT a combined image sampler: the HLSL declares Texture2D and SamplerState as two
//      separate objects, so the SPIR-V has an OpTypeImage and an OpTypeSampler variable, and each
//      descriptor type must match its variable.
//      D3D12 counterpart: t0 = SRV in a shader-visible CBV_SRV_UAV heap bound through a descriptor
//      table; s0 = static sampler baked into the root signature (no heap slot, no bind call).
//   3. A VkSampler object: LINEAR min/mag, LINEAR mipmap, WRAP (REPEAT) on U/V/W, anisotropy off,
//      no comparison, LOD bias 0 / maxLod unlimited — the same filtering D3D12's static sampler
//      expresses as D3D12_FILTER_MIN_MAG_MIP_LINEAR + WRAP.
//
// What is unchanged from depth_test (and must stay bit-identical so --freeze-time screenshots
// of the two examples show the same cube):
//   - the cube geometry (24 vertices, 4 per face, 36 uint16 indices, CCW from outside),
//   - the MVP assembly (RotateY(time*0.8) * RotateX(time*0.48), LookAt({2.6,2.0,3.4}),
//     Perspective(0.9 rad, aspect, 0.1, 100)),
//   - the depth attachment (D32_FLOAT, cleared to 1.0, LESS, depth writes on),
//   - back-face culling with frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = BACK
//     (measured for depth_test; the negative-height viewport does not flip which side is front),
//   - the 64-byte push constant block (TransformData { float4x4 mvp }, VERTEX, offset 0).
//
// UV convention (frozen contract, shared with D3D12): origin top-left, v grows downward.
//   The Vulkan side copies the vertex UVs VERBATIM and uploads the texel rows top-first:
//   GenerateCheckerPixels writes row y = 0 first and vkCmdCopyBufferToImage places buffer row 0
//   into image row 0 (texel y = 0); Vulkan samples texel (0, 0) at uv = (0, 0), which is exactly
//   D3D12's top-left texel. The negative-height viewport keeps the on-screen geometry orientation
//   the same as D3D12, so neither the UVs nor the image have to be flipped. (A flip would move the
//   red/green corner markers in the screenshot and the cross-backend pixel diff would explode.)
//
// Why this demo builds its own render pass / framebuffers / depth image / swap chain views instead
// of asking vk::Context: see depth_test/vulkan/DepthTestDemo.h — VkContext's render pass has only
// the color attachment, and a render pass is per-pass state, so each textured + depth example
// carries its own two-attachment pass (color + depth) built from the same swap chain images.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "Vertex.h"

namespace demo {

// Push constant block: must match `ConstantBuffer<TransformData> Transform : register(b0)` in
// shaders/texture_sampling.hlsl, 64 bytes. D3D12 passes the same 64 bytes as root constants.
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

// Demo contract expected by common::RunDemo: Init(context) / DrawFrame(context, info) / Shutdown(context).
class TextureSamplingDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;

        // The order follows the resource dependencies:
        //   render pass -> (swap chain views + depth view) -> framebuffers -> geometry
        //   -> texture (upload completes before the first frame) -> sampler -> descriptor set -> pipeline.
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreateTextureResources();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipeline();
    }

    // info.time drives the cube rotation (frozen to a fixed value by --freeze-time for screenshots).
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: the pipeline references the pipeline layout and
        // the render pass; the pipeline layout references the descriptor set layout; the descriptor
        // pool owns the descriptor set; framebuffers reference the image views; buffers/images free
        // their memory.
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // also frees the set
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);
        if (m_textureView) vkDestroyImageView(device, m_textureView, nullptr);
        if (m_textureImage) vkDestroyImage(device, m_textureImage, nullptr);
        if (m_textureMemory) vkFreeMemory(device, m_textureMemory, nullptr);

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

        m_pipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_textureView = VK_NULL_HANDLE;
        m_textureImage = VK_NULL_HANDLE;
        m_textureMemory = VK_NULL_HANDLE;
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
    }

private:
    // =======================================================================
    // 1. Render pass with TWO attachments: color (swap chain) + depth (D32_FLOAT).
    //    Identical to depth_test: the texture is sampled by the pixel shader, which does not add a
    //    render-pass attachment (a sampled image is not written by the pass).
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        // Attachment 0: the swap chain image the result is presented from (same as VkContext's pass).
        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // ClearRenderTargetView
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE; // must keep the color for presentation
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        // Attachment 1: the depth buffer.
        //   loadOp = CLEAR          -> writes the clear value 1.0 (farthest) into every texel first.
        //   storeOp = DONT_CARE     -> depth is only read/written inside this pass, never afterwards.
        //   initialLayout UNDEFINED -> contents from the previous frame are irrelevant (they are cleared).
        //   finalLayout DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> the layout the image ends the pass in.
        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // Where the attachments are expected to be while the subpass runs.
        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // The subpass: one color target plus the depth-stencil attachment. Without
        // pDepthStencilAttachment the pass would silently ignore attachment 1.
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // "external -> subpass 0" dependency covering color writes and depth tests; D3D12 expresses the
        // same ordering with a ResourceBarrier before the draw.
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
    // 2. Color image views: one per swap chain image (see depth_test for why the demo makes its own).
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
    // 3. Depth buffer: VkImage (D32_FLOAT, DEVICE_LOCAL) + VkImageView (aspect = DEPTH).
    //    Same setup as depth_test.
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

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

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
    //    The attachment order MUST match the render pass attachment indices (0 = color, 1 = depth).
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
    // 5. Geometry buffers: 24 vertices (20 bytes each = common::VertexPT) + 36 uint16 indices.
    //    Host-visible + coherent: the CPU writes once and the GPU reads them directly (D3D12: upload heap).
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
    // 6. Texture: VkImage (64x64 R8G8B8A8_UNORM) + staging upload + VkImageView.
    //    D3D12 counterpart (TextureSamplingResources.h):
    //      CreateCommittedResource(DEFAULT, COPY_DEST) + GetCopyableFootprints + UPLOAD staging
    //      + CopyTextureRegion + ResourceBarrier(COPY_DEST -> PIXEL_SHADER_RESOURCE) + SRV.
    //    Differences from D3D12 that matter here:
    //      * Vulkan has no implicit state tracking: every layout change is an explicit
    //        VkImageMemoryBarrier, and the barrier also carries the memory visibility
    //        (srcAccessMask / dstAccessMask). The texture needs TWO barriers around the copy.
    //      * No 256-byte row pitch padding: vkCmdCopyBufferToImage with bufferRowLength = 0 means
    //        "rows are tightly packed", so the 64 * 4 = 256-byte rows are copied straight across.
    // =======================================================================
    void CreateTextureResources() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        // The pixels come from the same generator as the D3D12 side, so both upload identical texels.
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kTextureWidth) * kTextureHeight * 4);
        GenerateCheckerPixels(pixels.data());

        // (a) The GPU-local texture image. TRANSFER_DST_BIT for the upload, SAMPLED_BIT because the
        //     pixel shader samples it through a sampled-image descriptor.
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kTextureFormat;
        imageInfo.extent = {kTextureWidth, kTextureHeight, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL; // sampled images must use optimal tiling
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_textureImage));

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_textureImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_textureMemory));
        VK_CHECK(vkBindImageMemory(device, m_textureImage, m_textureMemory, 0));

        // (b) Staging buffer: host-visible + coherent, usage TRANSFER_SRC_BIT. The CPU writes the
        //     tightly packed pixels (row 0 = top row = first bytes), then unmaps. Because the memory is
        //     coherent the writes are visible to the GPU without vkFlushMappedMemoryRanges.
        const VkDeviceSize stagingSize = static_cast<VkDeviceSize>(pixels.size());
        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        void* stagingMapped = nullptr;
        CreateHostBuffer(device, physical, stagingSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         stagingBuffer, stagingMemory, &stagingMapped);
        std::memcpy(stagingMapped, pixels.data(), pixels.size());
        vkUnmapMemory(device, stagingMemory);

        // (c) One-shot command buffer (own transient command pool): record the copy, submit it to the
        //     graphics queue and wait for the queue to go idle before releasing the staging buffer.
        //     D3D12 does the same with a temporary command allocator/list + ExecuteCommandLists + WaitForGpu().
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = m_context->GraphicsQueueFamily();
        VkCommandPool uploadPool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &uploadPool));

        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.commandPool = uploadPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1;
        VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdAlloc, &uploadCmd));

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(uploadCmd, &begin));

        // Barrier 1: UNDEFINED -> TRANSFER_DST_OPTIMAL.
        //   * Layout part: the image starts in UNDEFINED (its previous contents may be discarded), the
        //     copy engine writes in TRANSFER_DST_OPTIMAL. Naming UNDEFINED as oldLayout also tells the
        //     driver it does not have to preserve anything.
        //   * Execution/memory part: srcStage = TOP_OF_PIPE (the "start" of the queue) and
        //     dstStage = TRANSFER with TRANSFER_WRITE access: nothing in the copy may run before this
        //     barrier, and the copy's writes are ordered after it. Without the dstAccess flag the write
        //     is not guaranteed to be visible to vkCmdCopyBufferToImage.
        RecordImageBarrier(uploadCmd, m_textureImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        // The copy itself: one region, one mip level, one layer, the full 64x64 image.
        //   bufferOffset 0, bufferRowLength 0 = tightly packed rows (64 * 4 = 256 bytes per row),
        //   bufferImageHeight 0 = tightly packed slices (irrelevant for a 2D single-slice image).
        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {kTextureWidth, kTextureHeight, 1};
        vkCmdCopyBufferToImage(uploadCmd, stagingBuffer, m_textureImage,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        // Barrier 2: TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL.
        //   * Layout part: the pixel shader must read the image in SHADER_READ_ONLY_OPTIMAL, and that
        //     layout is also what the descriptor's imageLayout field promises.
        //   * Memory part: srcStage = TRANSFER + TRANSFER_WRITE (wait for the copy to finish),
        //     dstStage = FRAGMENT_SHADER + SHADER_READ (make the texels visible to texture sampling).
        //     The render pass cannot do this conversion for us: the sampled image is not one of its
        //     attachments, so only an explicit barrier orders the upload before the first draw.
        RecordImageBarrier(uploadCmd, m_textureImage,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        VK_CHECK(vkEndCommandBuffer(uploadCmd));

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &uploadCmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue)); // upload finished -> staging buffer and pool are safe to release

        vkDestroyCommandPool(device, uploadPool, nullptr); // also frees uploadCmd
        vkDestroyBuffer(device, stagingBuffer, nullptr);
        vkFreeMemory(device, stagingMemory, nullptr);

        // (d) The view the descriptor points to: color aspect, same R8G8B8A8_UNORM format, level 0 only.
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_textureImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = kTextureFormat;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &m_textureView));

        LOG_INFO("[Texture] %ux%u RGBA8 procedural texture uploaded (%llu-byte staging, TRANSFER_DST -> "
                 "SHADER_READ_ONLY_OPTIMAL, sampled image ready)",
                 kTextureWidth, kTextureHeight, static_cast<unsigned long long>(stagingSize));
    }

    // =======================================================================
    // 7. Sampler: LINEAR min/mag, LINEAR mipmap, REPEAT on U/V/W.
    //    D3D12 bakes the same thing into its root signature as a static sampler
    //    (MIN_MAG_MIP_LINEAR, WRAP, MaxAnisotropy 1, COMPARISON_FUNC_NEVER, LOD bias 0, MaxLOD = max).
    //    Vulkan has no static samplers: a VkSampler object must exist and be written into the descriptor.
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_LINEAR;               // D3D12: D3D12_FILTER_MIN_MAG_MIP_LINEAR
        info.minFilter = VK_FILTER_LINEAR;               //   blends the four nearest texels (smooth cell borders)
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; // matches the mip part of MIN_MAG_MIP_LINEAR;
                                                         //   the texture has one mip level, so LOD is always 0
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT; // D3D12: D3D12_TEXTURE_ADDRESS_MODE_WRAP
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;                // D3D12 MaxAnisotropy = 1 -> no anisotropy
        info.maxAnisotropy = 1.0f;                       // must still be a valid value (1.0..16.0)
        info.compareEnable = VK_FALSE;                   // D3D12: D3D12_COMPARISON_FUNC_NEVER
        info.compareOp = VK_COMPARE_OP_NEVER;            //   (a plain filter, not a comparison sampler)
        info.minLod = 0.0f;
        info.maxLod = VK_LOD_CLAMP_NONE;                 // D3D12: MaxLOD = D3D12_FLOAT32_MAX (unlimited)
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; // unused with REPEAT; D3D12 used OPAQUE_BLACK too
        info.unnormalizedCoordinates = VK_FALSE;         // UVs are in [0, 1]
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 8. Descriptor set layout + pool + set: binding 0 = SAMPLED_IMAGE, binding 1 = SAMPLER.
    //    Why two bindings of different types instead of one COMBINED_IMAGE_SAMPLER:
    //      shaders/texture_sampling.hlsl declares Texture2D gTexture (t0) and SamplerState gSampler (s0)
    //      as two separate objects. dxc's SPIR-V pass emits them as two separate variables
    //      (OpTypeImage with sampled=1 at set 0 binding 0, OpTypeSampler at set 0 binding 1 — mirrored
    //      by [[vk::binding(0, 0)]] / [[vk::binding(1, 0)]]), so the pipeline's descriptor types must
    //      match those variable types exactly. Binding a COMBINED_IMAGE_SAMPLER there would be a
    //      validation error and the shader would read garbage.
    //    D3D12 counterpart: t0 = SRV descriptor in a CBV_SRV_UAV heap (bound via descriptor table);
    //    s0 = static sampler in the root signature (no descriptor, no bind call).
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // only the pixel shader calls gTexture.Sample
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 2;
        layoutInfo.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

        // Pool sized for exactly what we need: one sampled-image descriptor + one sampler descriptor,
        // one set. (D3D12 equivalent: the shader-visible CBV_SRV_UAV heap holding the SRV.)
        VkDescriptorPoolSize poolSizes[2]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        poolSizes[0].descriptorCount = 1;
        poolSizes[1].type = VK_DESCRIPTOR_TYPE_SAMPLER;
        poolSizes[1].descriptorCount = 1;
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 2;
        poolInfo.pPoolSizes = poolSizes;
        VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_descriptorPool));

        VkDescriptorSetAllocateInfo setAlloc{};
        setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        setAlloc.descriptorPool = m_descriptorPool;
        setAlloc.descriptorSetCount = 1;
        setAlloc.pSetLayouts = &m_descriptorSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_descriptorSet));

        // Write both descriptors once. The texture and sampler never change, so the set is written in
        // Init and only bound (vkCmdBindDescriptorSets) every frame — like D3D12 creates the SRV once
        // and binds the table per frame.
        VkDescriptorImageInfo imageInfo{};
        imageInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
        imageInfo.imageView = m_textureView;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // must match the barrier above

        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // imageView / imageLayout ignored for SAMPLER

        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = m_descriptorSet;
        writes[0].dstBinding = 0;
        writes[0].dstArrayElement = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[0].pImageInfo = &imageInfo;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = m_descriptorSet;
        writes[1].dstBinding = 1;
        writes[1].dstArrayElement = 0;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[1].pImageInfo = &samplerInfo;
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
    }

    // =======================================================================
    // 9. Pipeline layout (descriptor set 0 + push constants) + VkPipeline (= PSO).
    //    Everything except the descriptor set / vertex layout is the same state depth_test uses:
    //    negative-height viewport, back-face culling with COUNTER_CLOCKWISE front faces, LESS depth
    //    test + depth write, no blending.
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.vs.spv");
        const auto psCode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.ps.spv");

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

        // 9.1 Vertex input: binding 0, stride 20 bytes (common::VertexPT: float3 position + float2 uv),
        //     two attributes: location 0 = POSITION (R32G32B32_SFLOAT @ 0),
        //                     location 1 = TEXCOORD (R32G32_SFLOAT @ 12).
        //     D3D12 counterpart: common::VertexPTInputLayout() (two D3D12_INPUT_ELEMENT_DESC).
        const VkVertexInputBindingDescription binding = common::VertexBindingDescription(sizeof(common::VertexPT));
        const auto attributes = common::VertexPTAttributes();
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
        vertexInput.pVertexAttributeDescriptions = attributes.data();

        // Triangle list: 36 indices = 12 triangles = 6 faces.
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // 9.2 Viewport with NEGATIVE height: the idiomatic Vulkan Y flip (D3D clip space is Y up,
        //     Vulkan NDC is Y down). Keeping it negative makes the picture match D3D12 pixel for pixel.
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

        // 9.3 Rasterization: same measured winding rule as depth_test.
        //     Faces are CCW when seen from outside; Perspective() keeps clip Y up; D3D12's
        //     FrontCounterClockwise = TRUE already accounts for the y-down screen mirror once, and
        //     the negative-height viewport cancels Vulkan's Y-down NDC, so the rasterizer judges the
        //     same un-mirrored winding on both backends:
        //         frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT.
        //     With CLOCKWISE the cube renders inside-out (measured on depth_test: 17.5% of pixels
        //     differ from D3D12, matching a reversed-culling CPU rasterizer to 0.0001%).
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.depthClampEnable = VK_FALSE;
        raster.rasterizerDiscardEnable = VK_FALSE;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_BACK_BIT;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.sampleShadingEnable = VK_FALSE;

        // 9.4 Depth/stencil: test ON, write ON, LESS comparison, no stencil (same as depth_test).
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;

        // 9.5 Blending: none, the opaque cube overwrites the color target.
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

        // 9.6 Pipeline layout = D3D12 root signature (minus the static sampler, which is a descriptor here):
        //     descriptor set 0 (layout above) + one push constant range covering Transform (b0),
        //     64 bytes, read by the vertex shader only.
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &m_descriptorSetLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 9.7 Assemble VkPipeline (= PSO) against our two-attachment render pass (D32_FLOAT depth).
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
        LOG_INFO("VkPipeline created (texture sampling: LINEAR+WRAP sampler, D32_FLOAT depth, back-face culling)");

        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // Per frame: compute the MVP on the CPU, bind pipeline + descriptor set, then one indexed draw.
    // (D3D12 per-frame order: SetGraphicsRootSignature/SetPipelineState -> SetGraphicsRoot32BitConstants
    //  -> SetDescriptorHeaps + SetGraphicsRootDescriptorTable -> IASetVertexBuffers/IASetIndexBuffer -> draw.)
    // =======================================================================
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        // Transform: the same formula, in the same association order, as the D3D12 side, so both
        // windows show the same pose down to the last bit of the uploaded matrix.
        // MVP = P * (V * W) (column-vector convention, so the rightmost matrix applies first).
        const common::float4x4 world = ComputeModelMatrix(time);
        const common::float4x4 view = ComputeViewMatrix();
        const common::float4x4 projection = ComputeProjectionMatrix();
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // Two clear values in attachment order: [0] = color, [1] = depth (1.0 = farthest, "empty").
        VkClearValue clears[2]{};
        clears[0].color.float32[0] = common::kClearColor[0];
        clears[0].color.float32[1] = common::kClearColor[1];
        clears[0].color.float32[2] = common::kClearColor[2];
        clears[0].color.float32[3] = common::kClearColor[3];
        clears[1].depthStencil.depth = 1.0f;
        clears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_renderPass;
        pass.framebuffer = m_framebuffers[frame.imageIndex]; // {color view, depth view}
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context->Extent();
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

        // Descriptor set 0 = { binding 0: texture (SAMPLED_IMAGE), binding 1: sampler (SAMPLER) }.
        // The set was written once in Init; binding state is per command buffer, so it is re-bound
        // every frame (D3D12 re-binds its SRV table every frame for the same reason).
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1,
                                &m_descriptorSet, 0, nullptr);

        // Push this frame's MVP into the pipeline layout's push constant range (D3D12:
        // SetGraphicsRoot32BitConstants on root parameter 0 with 16 DWORDs).
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);

        // Bind the vertex buffer (binding 0, offset 0) and the index buffer (uint16 indices).
        VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16);

        // 36 indices -> 12 triangles; each vertex transforms once and is reused by the faces that share it.
        vkCmdDrawIndexed(cmd, kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // -----------------------------------------------------------------------
    // CPU-side transforms: identical to the D3D12 side and to depth_test (common::CommonMath.h).
    // -----------------------------------------------------------------------
    common::float4x4 ComputeModelMatrix(float time) const {
        const float angle = time * 0.8f;
        return common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f));
    }

    common::float4x4 ComputeViewMatrix() const {
        return common::LookAt(common::float3{2.6f, 2.0f, 3.4f},
                              common::float3{0.0f, 0.0f, 0.0f},
                              common::float3{0.0f, 1.0f, 0.0f});
    }

    common::float4x4 ComputeProjectionMatrix() const {
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
    }

    // -----------------------------------------------------------------------
    // Procedural 64x64 RGBA8 texture: 8x8 cells, 8x8 texels each.
    // Verbatim copy of demo::TextureSamplingResources::GenerateCheckerPixels in
    // source/texture_sampling/d3d12/TextureSamplingResources.h (frozen contract: both backends must
    // upload bit-identical texels; that header cannot be included from the Vulkan demo because it
    // pulls in <windows.h> and <d3d12.h>). Keep the two copies in sync.
    //   * checker alternation (bright vs dim blue) exposes blurry / wrong filtering;
    //   * red increases with u (left -> right), green increases with v (top -> bottom), so a flipped V
    //     or mirrored U is obvious from the corner colors;
    //   * four distinct corner cells act as orientation markers:
    //       (0,0)=white (top-left), (7,0)=red (top-right), (0,7)=green (bottom-left), (7,7)=black.
    // -----------------------------------------------------------------------
    static void GenerateCheckerPixels(std::uint8_t* pixels) {
        constexpr uint32_t cells = kTextureWidth / kCellSize; // 8
        for (uint32_t y = 0; y < kTextureHeight; ++y) {
            for (uint32_t x = 0; x < kTextureWidth; ++x) {
                const uint32_t cx = x / kCellSize; // column 0..7, left -> right (u)
                const uint32_t cy = y / kCellSize; // row 0..7, top -> bottom (v)
                std::uint8_t r = 0, g = 0, b = 0;
                if (cx == 0 && cy == 0) {
                    r = 255; g = 255; b = 255; // top-left marker: white
                } else if (cx == cells - 1 && cy == 0) {
                    r = 255; g = 32; b = 32; // top-right marker: red
                } else if (cx == 0 && cy == cells - 1) {
                    r = 32; g = 255; b = 32; // bottom-left marker: green
                } else if (cx == cells - 1 && cy == cells - 1) {
                    r = 0; g = 0; b = 0; // bottom-right marker: black
                } else {
                    // R rises along u, G rises along v; B alternates like a checkerboard.
                    const bool bright = ((cx + cy) & 1u) == 0;
                    r = static_cast<std::uint8_t>(40 + (180 * cx) / (cells - 1));
                    g = static_cast<std::uint8_t>(40 + (180 * cy) / (cells - 1));
                    b = bright ? 240 : 60;
                }
                const std::size_t offset = (static_cast<std::size_t>(y) * kTextureWidth + x) * 4;
                pixels[offset + 0] = r;
                pixels[offset + 1] = g;
                pixels[offset + 2] = b;
                pixels[offset + 3] = 255; // opaque alpha (the PS also forces alpha to 1)
            }
        }
    }

    // -----------------------------------------------------------------------
    // Small helpers
    // -----------------------------------------------------------------------
    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("Vulkan: no memory type satisfies the requested resource properties");
    }

    // Host-visible + coherent buffer: CPU writes through the mapped pointer, GPU reads directly.
    // Used for the vertex/index buffers and for the temporary upload staging buffer.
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

    // One-image transition: records a VkImageMemoryBarrier (layout + stage/access masks) covering
    // the full color subresource.
    static void RecordImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                                   VkImageLayout newLayout, VkPipelineStageFlags srcStage,
                                   VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                                   VkAccessFlags dstAccess) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    // -----------------------------------------------------------------------
    // Scene data (frozen contract shared with the D3D12 side)
    // -----------------------------------------------------------------------
    static constexpr uint32_t kTextureWidth = 64;
    static constexpr uint32_t kTextureHeight = 64;
    static constexpr uint32_t kCellSize = 8; // 8 texels per cell -> 8x8 cells across the texture

    // D3D12 names the format DXGI_FORMAT_R8G8B8A8_UNORM; Vulkan spells it VK_FORMAT_R8G8B8A8_UNORM.
    static constexpr VkFormat kTextureFormat = VK_FORMAT_R8G8B8A8_UNORM;
    // Vulkan spells the 32-bit float depth format VK_FORMAT_D32_SFLOAT (D3D12: DXGI_FORMAT_D32_FLOAT).
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 24 vertices: 4 unique vertices per face, so every face maps the full 0..1 UV square.
    // (depth_test shared 8 corners because it only needed a position-dependent color; a texture
    // needs a separate UV per face corner, otherwise side/top faces would stretch one projection.)
    // Each face lists BL, BR, TR, TL as seen from OUTSIDE the cube, CCW in the right-handed system
    // (cross(BR-BL, TR-BL) points along the outward normal). UVs follow the top-left origin / v-down
    // contract: BL=(0,1), BR=(1,1), TR=(1,0), TL=(0,0) — used verbatim here, no flip (see the file header).
    // Copied verbatim from the D3D12 side (frozen contract).
    static inline const common::VertexPT kCubeVertices[24] = {
        // +Z face (outward +Z, screen right = +X, screen up = +Y)
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -Z face (outward -Z, screen right = -X, screen up = +Y)
        {{ 1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +X face (outward +X, screen right = -Z, screen up = +Y)
        {{ 1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -X face (outward -X, screen right = +Z, screen up = +Y)
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +Y face (outward +Y, screen right = +X, screen up = -Z)
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // -Y face (outward -Y, screen right = +X, screen up = +Z)
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 0.0f}},
    };

    // Two triangles per face: (BL, BR, TR) and (BL, TR, TL), CCW from outside like depth_test.
    // Copied verbatim from the D3D12 side (frozen contract).
    static inline const uint16_t kCubeIndices[36] = {
         0,  1,  2,  0,  2,  3, // +Z
         4,  5,  6,  4,  6,  7, // -Z
         8,  9, 10,  8, 10, 11, // +X
        12, 13, 14, 12, 14, 15, // -X
        16, 17, 18, 16, 18, 19, // +Y
        20, 21, 22, 20, 22, 23, // -Y
    };

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews; // one view per swap chain image, for our render pass
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_framebuffers;

    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    VkImage m_textureImage = VK_NULL_HANDLE;
    VkDeviceMemory m_textureMemory = VK_NULL_HANDLE;
    VkImageView m_textureView = VK_NULL_HANDLE;
    VkSampler m_sampler = VK_NULL_HANDLE;

    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
};

} // namespace demo