// ---------------------------------------------------------------------------
// [Cubemap Skybox] Vulkan example — cube map upload, sky + reflection passes
//
// Two draws per frame into the same two-attachment render pass (color + D32 depth, depth cleared
// to 1.0), the exact twin of source/cubemap_skybox/d3d12:
//   1. SKY pass    — fullscreen triangle (vkCmdDraw(3)), no vertex buffer; sky pipeline has
//                    cullMode NONE and depth test/write OFF; VS builds the camera ray from the
//                    per-pixel NDC and the pushed camera basis; PS samples the cubemap.
//   2. OBJECT pass — rotating cube (RotateY(t*0.8) * RotateX(t*0.48), camera (2.6, 2.0, 3.4),
//                    Perspective(0.9, aspect, 0.1, 100)); object pipeline has POSITION+NORMAL
//                    vertex input, cullMode BACK, frontFace COUNTER_CLOCKWISE, depth LESS + write;
//                    PS computes reflect(-V, N) and samples the same cubemap.
//
// What is new compared with texture_sampling (Vulkan):
//   1. A cube map image: VkImage with arrayLayers = 6 and flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
//      uploaded by ONE vkCmdCopyBufferToImage with 6 VkBufferImageCopy regions (baseArrayLayer 0..5,
//      layerCount 1, bufferOffset = face * 64*64*4), transitions UNDEFINED -> TRANSFER_DST_OPTIMAL
//      -> SHADER_READ_ONLY_OPTIMAL covering all 6 layers, then a VkImageView with
//      viewType = VK_IMAGE_VIEW_TYPE_CUBE, baseArrayLayer = 0, layerCount = 6.
//      D3D12 counterpart: Texture2D DepthOrArraySize = 6 + SRV D3D12_SRV_DIMENSION_TEXTURECUBE,
//      6 CopyTextureRegion calls (SubresourceIndex 0..5) with GetCopyableFootprints.
//   2. Sampler: LINEAR min/mag, LINEAR mipmap, CLAMP_TO_EDGE on U/V/W (D3D12 static sampler:
//      MIN_MAG_MIP_LINEAR + CLAMP; cube faces clamp at their borders instead of wrapping).
//   3. Two pipelines sharing one pipeline layout + descriptor set + render pass:
//        sky pipeline    : vertex input NONE, cull NONE, depth OFF (D3D12: InputLayout null)
//        object pipeline : binding 0 stride 24 (POSITION float3 @0, NORMAL float3 @12), cull BACK,
//                          depth LESS + write
//   4. Push constants (VERTEX stage, 128-byte range):
//        sky pass    pushes SkyData { right, up, forward, pad } = 64 bytes
//        object pass pushes TransformData { mvp, world }         = 128 bytes
//      (the 128-byte range is the guaranteed minimum; the object's mvp+world exactly fills it)
//
// Cube-map face order (frozen contract shared with D3D12):
//     layer 0 = +X, 1 = -X, 2 = +Y, 3 = -Y, 4 = +Z, 5 = -Z
//   with each face's row 0 = TOP row, copied top-first into layer i. Like texture_sampling, the
//   Vulkan side uploads the same rows top-first and uses the negative-height viewport, so no flip
//   or layer permutation is applied; the cross-backend PPM diff verifies the sampled orientation
//   matches D3D12 (see docs/cubemap_skybox.md for the measured result and the coordinate
//   conventions behind it).
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <array>
#include <cmath>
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

#include "../CubemapSkyboxData.h"

namespace demo {

// Push constant blocks: must match the HLSL cbuffers in shaders/cubemap_skybox_sky.hlsl and
// shaders/cubemap_skybox.hlsl.
struct SkyData {
    float right[4];
    float up[4];
    float forward[4];
    float pad[4];
};
static_assert(sizeof(SkyData) == 64, "SkyData must stay 64 bytes (matches HLSL SkyData)");

struct TransformData {
    common::float4x4 mvp;
    common::float4x4 world;
};
static_assert(sizeof(TransformData) == 128, "TransformData must stay 128 bytes (matches HLSL TransformData)");

// Demo contract expected by common::RunDemo: Init(context) / DrawFrame(context, info) / Shutdown(context).
class CubemapSkyboxDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreateCubeMapResources();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }
        if (m_objectPipeline) vkDestroyPipeline(device, m_objectPipeline, nullptr);
        if (m_skyPipeline) vkDestroyPipeline(device, m_skyPipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr);
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);
        if (m_cubeView) vkDestroyImageView(device, m_cubeView, nullptr);
        if (m_cubeImage) vkDestroyImage(device, m_cubeImage, nullptr);
        if (m_cubeMemory) vkFreeMemory(device, m_cubeMemory, nullptr);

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
        for (VkImageView view : m_colorViews) {
            if (view) vkDestroyImageView(device, view, nullptr);
        }
        if (m_renderPass) vkDestroyRenderPass(device, m_renderPass, nullptr);

        m_objectPipeline = VK_NULL_HANDLE;
        m_skyPipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_cubeView = VK_NULL_HANDLE;
        m_cubeImage = VK_NULL_HANDLE;
        m_cubeMemory = VK_NULL_HANDLE;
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
    static constexpr uint32_t kFaceSize = cubemap::kFaceSize;
    static constexpr uint32_t kFaceCount = cubemap::kFaceCount;
    static constexpr VkFormat kTextureFormat = VK_FORMAT_R8G8B8A8_UNORM;
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kIndexCount = 36;

    // =======================================================================
    // 1. Render pass: color (swap chain) + D32 depth, same as texture_sampling.
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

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
    // 2. Color image views: one per swap chain image (same as texture_sampling).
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
    // 3. Depth buffer: D32_SFLOAT image + view (same as texture_sampling).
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
    // 4. Framebuffers: {color view, depth view} per swap chain image.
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
    // 5. Geometry buffers: 24 vertices x 24 bytes (position + normal) + 36 uint16 indices.
    // =======================================================================
    void CreateGeometryBuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        void* vertexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(cubemap::kCubeVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_vertexBuffer, m_vertexMemory, &vertexMapped);
        std::memcpy(vertexMapped, cubemap::kCubeVertices, sizeof(cubemap::kCubeVertices));
        vkUnmapMemory(device, m_vertexMemory);

        void* indexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(cubemap::kCubeIndices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         m_indexBuffer, m_indexMemory, &indexMapped);
        std::memcpy(indexMapped, cubemap::kCubeIndices, sizeof(cubemap::kCubeIndices));
        vkUnmapMemory(device, m_indexMemory);
    }

    // =======================================================================
    // 6. Cube map: 6 layers x 64x64 R8G8B8A8_UNORM, CUBE_COMPATIBLE_BIT, 6 copy regions, one
    //    VK_IMAGE_VIEW_TYPE_CUBE view. D3D12 counterpart: DepthOrArraySize = 6 + TEXTURECUBE SRV.
    // =======================================================================
    void CreateCubeMapResources() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        std::vector<std::uint8_t> pixels = cubemap::GenerateSkyboxFaces();

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT; // mandatory for VK_IMAGE_VIEW_TYPE_CUBE
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kTextureFormat;
        imageInfo.extent = {kFaceSize, kFaceSize, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = kFaceCount; // 6 layers: +X, -X, +Y, -Y, +Z, -Z
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_cubeImage));

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_cubeImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_cubeMemory));
        VK_CHECK(vkBindImageMemory(device, m_cubeImage, m_cubeMemory, 0));

        // Staging buffer: all 6 faces tightly packed, face i at byte offset i * 64 * 64 * 4.
        const VkDeviceSize faceBytes = static_cast<VkDeviceSize>(kFaceSize) * kFaceSize * cubemap::kBytesPerPixel;
        const VkDeviceSize stagingSize = faceBytes * kFaceCount;
        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        void* stagingMapped = nullptr;
        CreateHostBuffer(device, physical, stagingSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         stagingBuffer, stagingMemory, &stagingMapped);
        std::memcpy(stagingMapped, pixels.data(), pixels.size());
        vkUnmapMemory(device, stagingMemory);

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

        // Barrier 1: UNDEFINED -> TRANSFER_DST_OPTIMAL covering all 6 layers.
        RecordImageBarrier(uploadCmd, m_cubeImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           kFaceCount);

        // 6 copy regions -> layer 0..5, rows packed top-first (bufferRowLength = 0).
        VkBufferImageCopy regions[kFaceCount]{};
        for (uint32_t face = 0; face < kFaceCount; ++face) {
            regions[face].bufferOffset = face * faceBytes;
            regions[face].bufferRowLength = 0;
            regions[face].bufferImageHeight = 0;
            regions[face].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            regions[face].imageSubresource.mipLevel = 0;
            regions[face].imageSubresource.baseArrayLayer = face;
            regions[face].imageSubresource.layerCount = 1;
            regions[face].imageOffset = {0, 0, 0};
            regions[face].imageExtent = {kFaceSize, kFaceSize, 1};
        }
        vkCmdCopyBufferToImage(uploadCmd, stagingBuffer, m_cubeImage,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kFaceCount, regions);

        // Barrier 2: TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL covering all 6 layers.
        RecordImageBarrier(uploadCmd, m_cubeImage,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                           kFaceCount);

        VK_CHECK(vkEndCommandBuffer(uploadCmd));

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &uploadCmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue));

        vkDestroyCommandPool(device, uploadPool, nullptr);
        vkDestroyBuffer(device, stagingBuffer, nullptr);
        vkFreeMemory(device, stagingMemory, nullptr);

        // Cube view: VK_IMAGE_VIEW_TYPE_CUBE, all 6 layers.
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_cubeImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        viewInfo.format = kTextureFormat;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = kFaceCount;
        VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &m_cubeView));

        LOG_INFO("[Cubemap] 6 x %ux%u RGBA8 faces uploaded (%llu-byte staging, 6 copy regions, "
                 "TRANSFER_DST -> SHADER_READ_ONLY_OPTIMAL, CUBE view ready)",
                 kFaceSize, kFaceSize, static_cast<unsigned long long>(stagingSize));
    }

    // =======================================================================
    // 7. Sampler: LINEAR min/mag, LINEAR mipmap, CLAMP_TO_EDGE on U/V/W.
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_LINEAR;
        info.minFilter = VK_FILTER_LINEAR;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;
        info.maxAnisotropy = 1.0f;
        info.compareEnable = VK_FALSE;
        info.compareOp = VK_COMPARE_OP_NEVER;
        info.minLod = 0.0f;
        info.maxLod = VK_LOD_CLAMP_NONE;
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        info.unnormalizedCoordinates = VK_FALSE;
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 8. Descriptor set: set 0 binding 0 = SAMPLED_IMAGE (cube view), binding 1 = SAMPLER.
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 2;
        layoutInfo.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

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

        VkDescriptorImageInfo imageInfo{};
        imageInfo.sampler = VK_NULL_HANDLE;
        imageInfo.imageView = m_cubeView;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler;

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
    // 9. Pipeline layout (set 0 + 128-byte push constant range) + TWO pipelines sharing it.
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData); // 128 bytes: sky pushes 64, object pushes 128
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &m_descriptorSetLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        VkViewport viewport{};
        viewport.x = 0.0f;
        viewport.y = static_cast<float>(extent.height);
        viewport.width = static_cast<float>(extent.width);
        viewport.height = -static_cast<float>(extent.height); // negative height: match D3D clip space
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

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.sampleShadingEnable = VK_FALSE;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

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

        // 9.1 Sky pipeline: no vertex input, no culling, depth OFF.
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox_sky.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox_sky.ps.spv");
            VkShaderModule vs = MakeShaderModule(device, vsCode);
            VkShaderModule ps = MakeShaderModule(device, psCode);

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps;
            stages[1].pName = "main";

            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_FALSE;
            depthStencil.depthWriteEnable = VK_FALSE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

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
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_skyPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // 9.2 Object pipeline: POSITION + NORMAL (stride 24), cull BACK, depth LESS + write.
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox.ps.spv");
            VkShaderModule vs = MakeShaderModule(device, vsCode);
            VkShaderModule ps = MakeShaderModule(device, psCode);

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps;
            stages[1].pName = "main";

            VkVertexInputBindingDescription binding{};
            binding.binding = 0;
            binding.stride = sizeof(cubemap::SkyboxVertex); // 24 bytes
            binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
            VkVertexInputAttributeDescription attributes[2]{};
            attributes[0].location = 0;
            attributes[0].binding = 0;
            attributes[0].format = VK_FORMAT_R32G32B32_SFLOAT; // POSITION
            attributes[0].offset = 0;
            attributes[1].location = 1;
            attributes[1].binding = 0;
            attributes[1].format = VK_FORMAT_R32G32B32_SFLOAT; // NORMAL
            attributes[1].offset = 12;

            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 1;
            vertexInput.pVertexBindingDescriptions = &binding;
            vertexInput.vertexAttributeDescriptionCount = 2;
            vertexInput.pVertexAttributeDescriptions = attributes;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_BACK_BIT;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_TRUE;
            depthStencil.depthWriteEnable = VK_TRUE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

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
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_objectPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("VkPipeline created x2 (cubemap skybox: sky fullscreen depth OFF, reflection cube "
                 "depth LESS + back-face culling, CUBE view, LINEAR+CLAMP_TO_EDGE)");
    }

    static VkShaderModule MakeShaderModule(VkDevice device, const std::vector<uint8_t>& code) {
        VkShaderModuleCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = code.size();
        info.pCode = reinterpret_cast<const uint32_t*>(code.data());
        VkShaderModule module = VK_NULL_HANDLE;
        VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
        return module;
    }

    // =======================================================================
    // Per frame: render pass -> bind set -> sky pipeline (push 64B, draw 3) -> object pipeline
    // (push 128B, bind VB/IB, draw 36).
    // =======================================================================
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return;
        }

        const float aspect = static_cast<float>(m_context->Extent().width) /
                             static_cast<float>(m_context->Extent().height);
        SkyData sky{};
        ComputeCameraBasis(sky, aspect);

        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {cubemap::kCameraEye[0], cubemap::kCameraEye[1], cubemap::kCameraEye[2]},
            {cubemap::kCameraTarget[0], cubemap::kCameraTarget[1], cubemap::kCameraTarget[2]},
            {cubemap::kCameraUp[0], cubemap::kCameraUp[1], cubemap::kCameraUp[2]});
        const common::float4x4 projection = common::Perspective(cubemap::kFovYRadians, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));
        transform.world = world;

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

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
        pass.framebuffer = m_framebuffers[frame.imageIndex];
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context->Extent();
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);

        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1,
                                &m_descriptorSet, 0, nullptr);

        // Pass 1: sky fullscreen triangle.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_skyPipeline);
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(sky), &sky);
        vkCmdDraw(cmd, 3, 1, 0, 0);

        // Pass 2: reflective cube.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_objectPipeline);
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);
        VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, kIndexCount, 1, 0, 0, 0);

        vkCmdEndRenderPass(cmd);
        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // Same camera basis arithmetic and association order as the D3D12 side, so the pushed float
    // values are bit-identical between backends.
    static void ComputeCameraBasis(SkyData& sky, float aspect) {
        const common::float3 eye{cubemap::kCameraEye[0], cubemap::kCameraEye[1], cubemap::kCameraEye[2]};
        const common::float3 target{cubemap::kCameraTarget[0], cubemap::kCameraTarget[1], cubemap::kCameraTarget[2]};
        const common::float3 up{cubemap::kCameraUp[0], cubemap::kCameraUp[1], cubemap::kCameraUp[2]};
        const common::float3 forward = common::Normalize(target - eye);
        const common::float3 right = common::Normalize(common::Cross(forward, up));
        const common::float3 trueUp = common::Cross(right, forward);
        const float tanHalfFov = std::tan(cubemap::kFovYRadians * 0.5f);
        const common::float3 rightScaled = right * (tanHalfFov * aspect);
        const common::float3 upScaled = trueUp * tanHalfFov;
        sky.right[0] = rightScaled.x; sky.right[1] = rightScaled.y; sky.right[2] = rightScaled.z; sky.right[3] = 0.0f;
        sky.up[0] = upScaled.x; sky.up[1] = upScaled.y; sky.up[2] = upScaled.z; sky.up[3] = 0.0f;
        sky.forward[0] = forward.x; sky.forward[1] = forward.y; sky.forward[2] = forward.z; sky.forward[3] = 0.0f;
        sky.pad[0] = sky.pad[1] = sky.pad[2] = sky.pad[3] = 0.0f;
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

    // One-image transition covering `layerCount` layers of mip 0 (all 6 for the cubemap).
    static void RecordImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                                   VkImageLayout newLayout, VkPipelineStageFlags srcStage,
                                   VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                                   VkAccessFlags dstAccess, uint32_t layerCount = 1) {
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
        barrier.subresourceRange.layerCount = layerCount;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vk::Context* m_context = nullptr;

    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews;
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_framebuffers;

    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    VkImage m_cubeImage = VK_NULL_HANDLE;
    VkDeviceMemory m_cubeMemory = VK_NULL_HANDLE;
    VkImageView m_cubeView = VK_NULL_HANDLE;
    VkSampler m_sampler = VK_NULL_HANDLE;

    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_skyPipeline = VK_NULL_HANDLE;
    VkPipeline m_objectPipeline = VK_NULL_HANDLE;
};

} // namespace demo