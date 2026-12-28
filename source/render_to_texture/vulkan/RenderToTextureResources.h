// ---------------------------------------------------------------------------
// [Render To Texture] Vulkan resources — creation and one-time setup
//
// Split from RenderToTextureDemo.h (same pattern as InstancingResources.h and with the D3D12
// twin's RenderToTextureResources.h): this file owns everything created once in Init():
//   1. Offscreen render pass: TWO attachments, color (R8G8B8A8_UNORM, CLEAR + STORE) and depth
//      (D32_SFLOAT, CLEAR, storeOp DONT_CARE). Color starts and ends in COLOR_ATTACHMENT_OPTIMAL:
//      the explicit pipeline barriers in RenderToTextureDemo.h do the layout transitions to/from
//      SHADER_READ_ONLY_OPTIMAL, mirroring D3D12's RENDER_TARGET <-> PIXEL_SHADER_RESOURCE.
//   2. Offscreen color image (VkImage, R8G8B8A8_UNORM, extent = swap chain extent) with usage
//      COLOR_ATTACHMENT_BIT | SAMPLED_BIT, plus TWO VkImageViews over that single image:
//        * m_offscreenAttachmentView — bound in the scene framebuffer (the "RTV")
//        * m_offscreenSampledView    — written into the present descriptor set binding 0 (the "SRV")
//      One image, two views exactly like the D3D12 side. The image is moved once in Init from
//      UNDEFINED to COLOR_ATTACHMENT_OPTIMAL (one-shot command buffer), because the offscreen
//      render pass declares initialLayout = COLOR_ATTACHMENT_OPTIMAL (D3D12: created in
//      RENDER_TARGET state).
//      Depth: VkImage D32_SFLOAT + VkImageView (aspect = DEPTH), used only by the scene pass.
//      Framebuffer: {color attachment view, depth view}, attachment order = render pass indices.
//   3. Cube geometry: 8 x common::VertexPC (192 bytes) + 36 uint16 indices (72 bytes) in
//      host-visible coherent buffers, verbatim copy of the D3D12 side (depth_test's cube).
//   4. Present sampler: POINT + CLAMP (VK_FILTER_NEAREST min/mag, NEAREST mipmap, CLAMP_TO_EDGE on
//      U/V/W, no anisotropy, no comparison, minLod 0, maxLod FLT_MAX).
//      D3D12 counterpart: static sampler s0 in the present root signature (no sampler heap).
//   5. Present descriptor set (set 0):
//        binding 0: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (gOffscreen, t0)  stage FRAGMENT
//        binding 1: VK_DESCRIPTOR_TYPE_SAMPLER       (gSampler, s0)    stage FRAGMENT
//      D3D12 counterpart: t0 = SRV descriptor table in a shader-visible heap.
//   6. TWO pipelines, one per pass:
//        scene   -> offscreen render pass (R8G8B8A8_UNORM + D32_SFLOAT depth), VertexPC input
//                   (binding 0, stride 24, locations 0/1), push constants 64 B VERTEX (b0 mvp),
//                   BACK culling + VK_FRONT_FACE_COUNTER_CLOCKWISE + LESS depth test/write,
//                   pipeline layout has ZERO descriptor sets (same as depth_test).
//        present -> VkContext's own color-only render pass (swap chain format, CLEAR, final
//                   PRESENT_SRC_KHR); EMPTY vertex input (SV_VertexID only), cull NONE, depth test
//                   OFF, descriptor set 0 bound, no push constants.
//
// Lifetime: created once in Init() for the fixed 1280x720 window and released in Shutdown()
// after WaitIdle(). A resize would recreate the offscreen color, depth, views, framebuffer and
// the present descriptor's image view (all in CreateOffscreenTargets).
//
// Mapping table (D3D12 <-> Vulkan):
//   RTV + DSV + SRV (one texture, two views)     <-> VkImage + two VkImageViews + attachment/depth framebuffer
//   RENDER_TARGET <-> COLOR_ATTACHMENT_OPTIMAL   <-> VkImageMemoryBarrier (oldLayout/newLayout)
//   PIXEL_SHADER_RESOURCE <-> SHADER_READ_ONLY_OPTIMAL <-> VkImageMemoryBarrier
//   t0 SRV table + static sampler s0 POINT/CLAMP <-> descriptor set 0: binding 0 SAMPLED_IMAGE, binding 1 SAMPLER
//   DrawInstanced(3, 1, 0, 0), empty input layout <-> vkCmdDraw(3, 1, 0, 0), zero vertex bindings/attributes
//   b0 root constants 64 B (scene pass only)     <-> push constants 64 B, VERTEX stage
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cfloat>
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
// shaders/render_to_texture_scene.hlsl (64 bytes). D3D12 passes the same 64 bytes as root constants.
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

class RenderToTextureResources {
public:
    static constexpr VkFormat kOffscreenFormat = VK_FORMAT_R8G8B8A8_UNORM; // RGBA8 offscreen color
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;         // offscreen depth (same as depth_test)
    static constexpr uint32_t kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 cube corners + per-vertex colors identical to depth_test / the D3D12 twin (frozen contract).
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.0f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 uint16 indices, every face CCW from outside (same as depth_test; frontFace = COUNTER_CLOCKWISE).
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    void Init(vk::Context& context) {
        m_context = &context;

        // Same dependency order as the other Vulkan demos: render pass -> offscreen targets /
        // framebuffer (+ one-time layout transition) -> geometry -> sampler -> descriptors -> pipelines.
        CreateOffscreenRenderPass();
        CreateOffscreenTargets();
        CreateGeometryBuffers();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // --- scene pass (pass 1: cube -> offscreen) ---
    VkRenderPass OffscreenRenderPass() const { return m_offscreenRenderPass; }
    VkFramebuffer OffscreenFramebuffer() const { return m_offscreenFramebuffer; }
    VkPipelineLayout ScenePipelineLayout() const { return m_scenePipelineLayout; }
    VkPipeline ScenePipeline() const { return m_scenePipeline; }
    VkImage OffscreenColorImage() const { return m_offscreenImage; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- present pass (pass 2: offscreen sampled image -> back buffer) ---
    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_descriptorSet; }

    // Records a layout transition on the offscreen color image (COLOR_ATTACHMENT_OPTIMAL <->
    // SHADER_READ_ONLY_OPTIMAL). RenderToTextureDemo.h calls this once after the scene pass and
    // once after the present pass — the Vulkan twin of D3D12's two offscreen ResourceBarriers.
    void RecordOffscreenBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                                VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_offscreenImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: pipelines reference their layouts (and the
        // render passes); the present layout references the descriptor set layout; the pool owns
        // the descriptor set; the sampler and the sampled view were written into the descriptor;
        // the framebuffer references the attachment + depth views; images free their memory.
        if (m_presentPipeline) vkDestroyPipeline(device, m_presentPipeline, nullptr);
        if (m_scenePipeline) vkDestroyPipeline(device, m_scenePipeline, nullptr);
        if (m_presentPipelineLayout) vkDestroyPipelineLayout(device, m_presentPipelineLayout, nullptr);
        if (m_scenePipelineLayout) vkDestroyPipelineLayout(device, m_scenePipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // also frees the set
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        if (m_offscreenFramebuffer) vkDestroyFramebuffer(device, m_offscreenFramebuffer, nullptr);
        if (m_depthView) vkDestroyImageView(device, m_depthView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);
        if (m_offscreenAttachmentView) vkDestroyImageView(device, m_offscreenAttachmentView, nullptr);
        if (m_offscreenSampledView) vkDestroyImageView(device, m_offscreenSampledView, nullptr);
        if (m_offscreenImage) vkDestroyImage(device, m_offscreenImage, nullptr);
        if (m_offscreenMemory) vkFreeMemory(device, m_offscreenMemory, nullptr);
        if (m_offscreenRenderPass) vkDestroyRenderPass(device, m_offscreenRenderPass, nullptr);

        m_presentPipeline = VK_NULL_HANDLE;
        m_scenePipeline = VK_NULL_HANDLE;
        m_presentPipelineLayout = VK_NULL_HANDLE;
        m_scenePipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_offscreenFramebuffer = VK_NULL_HANDLE;
        m_depthView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        m_offscreenAttachmentView = VK_NULL_HANDLE;
        m_offscreenSampledView = VK_NULL_HANDLE;
        m_offscreenImage = VK_NULL_HANDLE;
        m_offscreenMemory = VK_NULL_HANDLE;
        m_offscreenRenderPass = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. Offscreen render pass: TWO attachments — color (RGBA8, CLEAR + STORE) and depth
    //    (D32_SFLOAT, CLEAR, storeOp DONT_CARE).
    //    The color attachment's initialLayout and finalLayout are BOTH COLOR_ATTACHMENT_OPTIMAL:
    //    the explicit vkCmdPipelineBarrier calls in RenderToTextureDemo.h move the image to
    //    SHADER_READ_ONLY_OPTIMAL after the scene pass and back to COLOR_ATTACHMENT_OPTIMAL after
    //    the present pass (D3D12 spells the same two transitions RENDER_TARGET ->
    //    PIXEL_SHADER_RESOURCE -> RENDER_TARGET). It is NOT finalLayout = SHADER_READ_ONLY_OPTIMAL,
    //    so the layout the image actually has after the pass is exactly the oldLayout the barrier
    //    names and the barrier's srcAccessMask (COLOR_ATTACHMENT_WRITE) matches the writes.
    //    The image is moved once UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL in CreateOffscreenTargets()
    //    so the first pass begins in the layout its initialLayout promises (D3D12: created in
    //    RENDER_TARGET state).
    // =======================================================================
    void CreateOffscreenRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = kOffscreenFormat;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearRenderTargetView(kClearColor)
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // keep the result: pass 2 samples this image
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; // depth is never read after the pass
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; // contents discarded by the clear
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

        // Two dependencies (same pair depth_test uses for its color+depth pass):
        //   external -> subpass 0 : nothing before the pass is sampled here, but the pass's color and
        //                           depth writes wait for COLOR_ATTACHMENT_OUTPUT / fragment tests and
        //                           for the layout transition of the color attachment into
        //                           COLOR_ATTACHMENT_OPTIMAL.
        //   subpass 0 -> external : every color/depth write of the pass is made visible to the
        //                           FRAGMENT_SHADER read (the present pass sampling the color image)
        //                           and to the next frame's COLOR_ATTACHMENT_OUTPUT writes, which is
        //                           what the manual barriers after vkCmdEndRenderPass then transition.
        VkSubpassDependency dependencies[2]{};
        dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        dependencies[0].dstSubpass = 0;
        dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        dependencies[0].srcAccessMask = 0;
        dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        dependencies[1].srcSubpass = 0;
        dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependencies[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        const VkAttachmentDescription attachments[2] = {color, depth};
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 2;
        info.pAttachments = attachments;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 2;
        info.pDependencies = dependencies;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_offscreenRenderPass));
    }

    // =======================================================================
    // 2. Offscreen color + depth targets, their views and the single framebuffer.
    //    The color image is NOT a swap chain image: it is a plain device-local VkImage created in
    //    UNDEFINED and moved once to COLOR_ATTACHMENT_OPTIMAL, and it gets TWO views over the same
    //    GPU image:
    //      * m_offscreenAttachmentView — the scene framebuffer's color attachment (pass 1 writes it)
    //      * m_offscreenSampledView    — the descriptor's SAMPLED_IMAGE (pass 2 samples it)
    //    The depth image gives the cube its own depth test inside pass 1 only; the present pass
    //    runs in VkContext's color-only render pass and never touches it.
    // =======================================================================
    void CreateOffscreenTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- offscreen color image: R8G8B8A8_UNORM, COLOR_ATTACHMENT_BIT | SAMPLED_BIT ---
        VkImageCreateInfo colorInfo{};
        colorInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        colorInfo.imageType = VK_IMAGE_TYPE_2D;
        colorInfo.format = kOffscreenFormat;
        colorInfo.extent = {extent.width, extent.height, 1};
        colorInfo.mipLevels = 1;
        colorInfo.arrayLayers = 1;
        colorInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        colorInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        colorInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        colorInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        colorInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &colorInfo, nullptr, &m_offscreenImage));

        VkMemoryRequirements colorRequirements{};
        vkGetImageMemoryRequirements(device, m_offscreenImage, &colorRequirements);
        VkMemoryAllocateInfo colorAlloc{};
        colorAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        colorAlloc.allocationSize = colorRequirements.size;
        colorAlloc.memoryTypeIndex = FindMemoryType(physical, colorRequirements.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &colorAlloc, nullptr, &m_offscreenMemory));
        VK_CHECK(vkBindImageMemory(device, m_offscreenImage, m_offscreenMemory, 0));

        // Two views over the one image (D3D12: RTV + SRV). Same format/aspect/level; kept as two
        // separate objects so the code reads like the D3D12 twin (view for the attachment, view for
        // the descriptor) and so either can later change independently (e.g. a swizzle on the SRV).
        auto makeColorView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kOffscreenFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeColorView(m_offscreenImage, m_offscreenAttachmentView);
        makeColorView(m_offscreenImage, m_offscreenSampledView);

        // --- offscreen depth image: D32_SFLOAT, depth attachment only ---
        VkImageCreateInfo depthInfo{};
        depthInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthInfo.imageType = VK_IMAGE_TYPE_2D;
        depthInfo.format = kDepthFormat;
        depthInfo.extent = {extent.width, extent.height, 1};
        depthInfo.mipLevels = 1;
        depthInfo.arrayLayers = 1;
        depthInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depthInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depthInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &depthInfo, nullptr, &m_depthImage));

        VkMemoryRequirements depthRequirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &depthRequirements);
        VkMemoryAllocateInfo depthAlloc{};
        depthAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAlloc.allocationSize = depthRequirements.size;
        depthAlloc.memoryTypeIndex = FindMemoryType(physical, depthRequirements.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &depthAlloc, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = m_depthImage;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = kDepthFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthViewInfo.subresourceRange.baseMipLevel = 0;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.baseArrayLayer = 0;
        depthViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &depthViewInfo, nullptr, &m_depthView));

        // --- the single offscreen framebuffer: attachment order = render pass indices {color, depth} ---
        const VkImageView attachments[2] = {m_offscreenAttachmentView, m_depthView};
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_offscreenRenderPass;
        fbInfo.attachmentCount = 2;
        fbInfo.pAttachments = attachments;
        fbInfo.width = extent.width;
        fbInfo.height = extent.height;
        fbInfo.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_offscreenFramebuffer));

        // --- one-time layout transition: UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL ---
        // The offscreen render pass declares initialLayout = COLOR_ATTACHMENT_OPTIMAL, so before
        // the first pass begins the image must actually be in that layout. D3D12 gets this for free
        // by creating the resource in D3D12_RESOURCE_STATE_RENDER_TARGET; Vulkan images always
        // start in UNDEFINED and need an explicit barrier. One-shot command buffer + queue wait,
        // same helper pattern as the texture upload in texture_sampling.
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = m_context->GraphicsQueueFamily();
        VkCommandPool initPool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &initPool));

        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.commandPool = initPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1;
        VkCommandBuffer initCmd = VK_NULL_HANDLE;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdAlloc, &initCmd));

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(initCmd, &begin));

        // Layout only (no data is written or read yet): srcStage TOP_OF_PIPE / access 0,
        // dstStage COLOR_ATTACHMENT_OUTPUT / COLOR_ATTACHMENT_WRITE for the first scene pass.
        RecordImageBarrier(initCmd, m_offscreenImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(initCmd));

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &initCmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue));

        vkDestroyCommandPool(device, initPool, nullptr); // also frees initCmd

        LOG_INFO("[RenderToTexture] offscreen %ux%u R8G8B8A8_UNORM (VkImage COLOR_ATTACHMENT|SAMPLED, initial -> COLOR_ATTACHMENT_OPTIMAL) + %s depth ready; attachment + sampled views (one image, two views); present sampler POINT+CLAMP",
                 extent.width, extent.height, "D32_SFLOAT");
    }

    // =======================================================================
    // 3. Cube geometry: 8 x VertexPC (192 bytes) + 36 uint16 indices (72 bytes), same as depth_test.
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
    // 4. Present sampler: POINT min/mag, POINT mipmap, CLAMP_TO_EDGE on U/V/W.
    //    D3D12 bakes the same thing into its present root signature as a static sampler
    //    (D3D12_FILTER_MIN_MAG_MIP_POINT, CLAMP on U/V/W, MaxAnisotropy 1, COMPARISON_FUNC_NEVER,
    //    LOD bias 0, MinLOD 0, MaxLOD = D3D12_FLOAT32_MAX, BORDER_COLOR_OPAQUE_BLACK).
    //    Why POINT + CLAMP: pass 2 is a 1:1 1280x720 copy of a 1280x720 offscreen texture (one
    //    screen pixel = one texel center), nearest filtering reproduces the rendered texel exactly,
    //    and CLAMP keeps the fullscreen triangle's uv outside [0, 1] on the border.
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_NEAREST;               // D3D12: D3D12_FILTER_MIN_MAG_MIP_POINT
        info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; // D3D12: D3D12_TEXTURE_ADDRESS_MODE_CLAMP
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;                 // D3D12 MaxAnisotropy = 1 -> no anisotropy
        info.maxAnisotropy = 1.0f;                        // must still be a valid value (1.0..16.0)
        info.compareEnable = VK_FALSE;                    // D3D12: D3D12_COMPARISON_FUNC_NEVER
        info.compareOp = VK_COMPARE_OP_NEVER;
        info.minLod = 0.0f;
        info.maxLod = FLT_MAX;                            // D3D12: MaxLOD = D3D12_FLOAT32_MAX (unlimited)
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; // unused with CLAMP; D3D12 used OPAQUE_BLACK too
        info.unnormalizedCoordinates = VK_FALSE;          // UVs are normalized [0, 1]
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 5. Descriptor set layout + pool + set for the present pass:
    //      binding 0: SAMPLED_IMAGE (gOffscreen, t0)  FRAGMENT
    //      binding 1: SAMPLER       (gSampler, s0)    FRAGMENT
    //    Same two separate bindings as texture_sampling (render_to_texture_present.hlsl declares
    //    Texture2D + SamplerState as two objects, and dxc emits an OpTypeImage and an OpTypeSampler
    //    variable at [[vk::binding(0, 0)]] / [[vk::binding(1, 0)]]).
    //    D3D12 counterpart: t0 SRV in a shader-visible descriptor table + static sampler s0.
    //    Written ONCE in Init (the offscreen image view and the sampler never change) and bound
    //    per frame with vkCmdBindDescriptorSets; D3D12 also creates SRV + sampler once.
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // only the pixel shader calls gOffscreen.Sample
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
        imageInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
        imageInfo.imageView = m_offscreenSampledView;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // matches the barrier between the passes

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
    // 6. Two pipelines, one per pass.
    //    Scene pipeline  : against m_offscreenRenderPass; VertexPC input (binding 0, stride 24,
    //                      locations 0 = POSITION, 1 = COLOR); layout = push constants only
    //                      (64 bytes, VERTEX, b0 mvp); BACK culling + CCW front + LESS depth
    //                      test/write; no blending — same state as depth_test.
    //    Present pipeline: against VkContext's own RenderPass() (swap chain format, CLEAR, final
    //                      PRESENT_SRC_KHR); EMPTY vertex input (SV_VertexID only); cull NONE;
    //                      depth test/write OFF; layout = descriptor set 0, NO push constants.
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

        // Shared state used by both pipelines --------------------------------
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // Viewport with NEGATIVE height: the same Y flip as depth_test / texture_sampling /
        // instancing. It makes the offscreen image match D3D12 top-left-origin orientation, and
        // the present pass (same negative-height viewport) therefore displays it upright without
        // flipping any UV.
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

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.sampleShadingEnable = VK_FALSE;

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

        // -------- scene pipeline (cube -> offscreen RGBA8 + D32 depth) --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.ps.spv");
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

            // Vertex input: binding 0, stride 24 (common::VertexPC), locations 0 = POSITION
            // (R32G32B32_SFLOAT @ 0), 1 = COLOR (R32G32B32_SFLOAT @ 12) — the locations dxc
            // assigns in render_to_texture_scene.hlsl's VSInput declaration order.
            // D3D12 counterpart: common::VertexPCInputLayout().
            const VkVertexInputBindingDescription binding =
                common::VertexBindingDescription(sizeof(common::VertexPC));
            const auto attributes = common::VertexPCAttributes();
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 1;
            vertexInput.pVertexBindingDescriptions = &binding;
            vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
            vertexInput.pVertexAttributeDescriptions = attributes.data();

            // Rasterization: same measured winding rule as depth_test: faces are CCW from outside,
            // the negative-height viewport cancels Vulkan's Y-down NDC, so
            // frontFace = COUNTER_CLOCKWISE + cullMode = BACK culls the right faces
            // (D3D12: CullMode = BACK, FrontCounterClockwise = TRUE).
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

            // Scene pipeline layout = D3D12 scene root signature: push constants only, NO descriptor
            // sets (the mvp arrives through push constants), 64 bytes read by the vertex shader.
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(TransformData);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 0;
            layoutInfo.pSetLayouts = nullptr;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_scenePipelineLayout));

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
            info.layout = m_scenePipelineLayout;
            info.renderPass = m_offscreenRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_scenePipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- present pipeline (fullscreen triangle: offscreen sampled image -> back buffer) --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.spv");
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
            // triangle, so no vertex buffer is bound and zero bindings/attributes are declared
            // (D3D12: InputLayout = {nullptr, 0}).
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            // Culling NONE: the fullscreen triangle's winding depends on the Y flip and is irrelevant
            // because it must always cover the viewport (D3D12: D3D12_CULL_MODE_NONE).
            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            // No depth buffer in the present pass at all (VkContext's render pass has no depth
            // attachment; D3D12: DSVFormat = UNKNOWN, DepthEnable = FALSE).
            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_FALSE;
            depthStencil.depthWriteEnable = VK_FALSE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            // Present pipeline layout = D3D12 present root signature: descriptor set 0 (sampled
            // image + sampler), NO push constants.
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_descriptorSetLayout;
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
            // initialLayout UNDEFINED, finalLayout PRESENT_SRC_KHR — the same pass every simple demo
            // draws into, reused here for the present pass (D3D12 uses the back-buffer RTV).
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_presentPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("VkPipeline created (scene pass -> offscreen R8G8B8A8_UNORM + D32_SFLOAT depth, back-face culling; "
                 "present pass -> back buffer, SV_VertexID fullscreen triangle, no depth)");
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
    // the full color subresource. Same helper as texture_sampling.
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

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    // Offscreen target: one color image + two views (attachment / sampled), one depth image + view.
    VkRenderPass m_offscreenRenderPass = VK_NULL_HANDLE;
    VkImage m_offscreenImage = VK_NULL_HANDLE;
    VkDeviceMemory m_offscreenMemory = VK_NULL_HANDLE;
    VkImageView m_offscreenAttachmentView = VK_NULL_HANDLE;
    VkImageView m_offscreenSampledView = VK_NULL_HANDLE;
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    VkFramebuffer m_offscreenFramebuffer = VK_NULL_HANDLE;

    // Scene cube geometry.
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // Present pass: sampler + descriptor set 0 (sampled image + sampler).
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    // Two pipelines, one per pass.
    VkPipelineLayout m_scenePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_scenePipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;
};

} // namespace demo