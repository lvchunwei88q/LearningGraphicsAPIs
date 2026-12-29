// ---------------------------------------------------------------------------
// [Resource States] Vulkan resources — creation and one-time setup
//
// Split from ResourceStatesDemo.h (same pattern as DeferredMrtResources.h and the D3D12 twin's
// ResourceStatesResources.h). Everything created once in Init():
//   1. Scene render pass: ONE color attachment (offscreen) + depth:
//        color 0: VK_FORMAT_R8G8B8A8_UNORM,  CLEAR + STORE, initialLayout = finalLayout = COLOR_ATTACHMENT_OPTIMAL
//        depth 2: VK_FORMAT_D32_SFLOAT,       CLEAR + STORE, initialLayout = finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//      The color attachment starts and ends in COLOR_ATTACHMENT_OPTIMAL: the explicit layout
//      transitions in ResourceStatesDemo.h move the offscreen image through
//      SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL -> GENERAL -> SHADER_READ_ONLY_OPTIMAL ->
//      COLOR_ATTACHMENT_OPTIMAL every frame (D3D12: RENDER_TARGET -> PIXEL_SHADER_RESOURCE ->
//      COPY_SOURCE -> UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE -> RENDER_TARGET). The depth
//      attachment never leaves DEPTH_STENCIL_ATTACHMENT_OPTIMAL after Init (D3D12: DEPTH_WRITE).
//   2. Images (extent = swap chain extent):
//        offscreen  : VK_FORMAT_R8G8B8A8_UNORM, VkImageUsageFlags = COLOR_ATTACHMENT_BIT | SAMPLED_BIT |
//                     TRANSFER_SRC_BIT | STORAGE_BIT. THREE views over the one image, mirroring the
//                     D3D12 RTV / SRV / UAV split:
//                       * m_offscreenAttachmentView — bound in the scene framebuffer (the "RTV")
//                       * m_offscreenSampledView    — display descriptor set binding 0 (the "SRV",
//                                                     imageLayout SHADER_READ_ONLY_OPTIMAL)
//                       * m_offscreenStorageView    — compute descriptor set binding 0 (the "UAV",
//                                                     imageLayout GENERAL)
//        copyTarget : VK_FORMAT_R8G8B8A8_UNORM, usage = TRANSFER_DST_BIT only, ONE view is NOT needed
//                     (it is never rendered to or sampled). It is moved once UNDEFINED ->
//                     TRANSFER_DST_OPTIMAL in Init and stays there for the whole run — the exact
//                     twin of D3D12's copyTarget created in COPY_DEST and never transitioned
//                     (D3D12 requires COPY_DEST as the copy destination; Vulkan requires
//                     TRANSFER_DST_OPTIMAL).
//        depth      : VK_FORMAT_D32_SFLOAT, usage = DEPTH_STENCIL_ATTACHMENT_BIT, one DEPTH-aspect
//                     view for the scene framebuffer.
//      All three images are moved once UNDEFINED -> their starting layout in Init (one-shot
//      command buffer + queue wait), the Vulkan twin of D3D12 creating resources directly in
//      RENDER_TARGET / COPY_DEST / DEPTH_WRITE.
//   3. Cube geometry: 8 x common::VertexPC (192 bytes) + 36 uint16 indices (72 bytes) in
//      host-visible coherent buffers, verbatim copy of the D3D12 side (depth_test's cube).
//   4. Display sampler: POINT + CLAMP (VK_FILTER_NEAREST, CLAMP_TO_EDGE on U/V/W, no anisotropy,
//      no comparison, minLod 0, maxLod FLT_MAX) — twin of D3D12's static sampler s0.
//   5. TWO descriptor set layouts / sets (one per consuming pass, because the same offscreen image
//      is read through a sampled-image view in the display pass and written through a storage-image
//      view in the compute pass):
//        display set (set 0): binding 0 SAMPLED_IMAGE (gSource, t0) FRAGMENT
//                             binding 1 SAMPLER       (gSampler, s0) FRAGMENT
//        compute set (set 0): binding 0 STORAGE_IMAGE (gTarget, u0) COMPUTE
//      D3D12 counterpart: one shader-visible SRV/UAV heap with index 0 = SRV, index 1 = UAV, plus
//      the static sampler s0. Both sets are written once in Init (views + sampler never change).
//   6. THREE pipelines / pipeline layouts:
//        scene   -> m_sceneRenderPass (offscreen + depth), VertexPC input (binding 0, stride 24,
//                   locations 0/1), push constants 64 B {mvp} VERTEX only, BACK culling + CCW,
//                   LESS depth test/write, one blend attachment disabled.
//        display -> m_context->RenderPass() (swap chain format, CLEAR, final PRESENT_SRC_KHR), EMPTY
//                   vertex input (SV_VertexID fullscreen triangle), cull NONE, depth OFF,
//                   descriptor set 0 = display set, no push constants.
//        compute -> vkCreateComputePipelines (resource_states_compute.cs.spv), descriptor set 0 =
//                   compute set, push constants 8 B {uint width; uint height} COMPUTE only.
//
// Mapping table (D3D12 <-> Vulkan), also embedded in ResourceStatesDemo.h next to the transitions:
//   RENDER_TARGET -> PIXEL_SHADER_RESOURCE       <-> COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> COPY_SOURCE         <-> SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL
//   COPY_SOURCE -> UNORDERED_ACCESS              <-> TRANSFER_SRC_OPTIMAL -> GENERAL
//   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE    <-> GENERAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> RENDER_TARGET       <-> SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL
//   CopyTextureRegion(offscreen -> copyTarget)   <-> vkCmdCopyImage (offscreen -> copyTarget)
//   copyTarget stays COPY_DEST                   <-> copyTarget stays TRANSFER_DST_OPTIMAL
//   UAV barrier after Dispatch                   <-> GENERAL -> GENERAL memory barrier, COMPUTE write -> FRAGMENT read
//   u0 UAV table (heap index 1)                  <-> set 0 binding 0 STORAGE_IMAGE (GENERAL layout)
//   b0 {uint width; uint height} (2 DWORDs)      <-> push constants 8 bytes, COMPUTE stage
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

// Push constant block of the scene pass: must match `ConstantBuffer<TransformData> Transform : register(b0)`
// in shaders/resource_states_scene.hlsl (64 bytes = one float4x4 mvp). D3D12 passes the same 64
// bytes as 16 root constants visible to the VERTEX stage.
struct TransformData {
    common::float4x4 mvp; // world * view * projection
};
static_assert(sizeof(TransformData) == 64, "TransformData must be 64 bytes (one float4x4)");

// Push constant block of the compute pass: must match `ConstantBuffer<ComputeParams> Params : register(b0)`
// in shaders/resource_states_compute.hlsl (8 bytes). D3D12 passes the same two DWORDs as root constants.
struct ComputeParams {
    std::uint32_t width;
    std::uint32_t height;
};
static_assert(sizeof(ComputeParams) == 8, "ComputeParams must be 8 bytes (width, height)");

class ResourceStatesResources {
public:
    static constexpr VkFormat kOffscreenFormat = VK_FORMAT_R8G8B8A8_UNORM; // RT + SRV + UAV + transfer src
    static constexpr VkFormat kCopyTargetFormat = VK_FORMAT_R8G8B8A8_UNORM; // transfer dst only
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;          // scene pass depth
    static constexpr uint32_t kCubeIndexCount = 36;                         // 6 faces * 2 triangles * 3 indices
    static constexpr uint32_t kThreadGroupSize = 8;                         // [numthreads(8, 8, 1)]

    // The five layouts the offscreen image walks through every frame. The [STATE] log prints these
    // names (the Vulkan twin of D3D12's D3D12_RESOURCE_STATES names).
    static const char* LayoutName(VkImageLayout layout) {
        switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return "COLOR_ATTACHMENT_OPTIMAL";
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return "SHADER_READ_ONLY_OPTIMAL";
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return "TRANSFER_SRC_OPTIMAL";
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return "TRANSFER_DST_OPTIMAL";
        case VK_IMAGE_LAYOUT_GENERAL: return "GENERAL";
        case VK_IMAGE_LAYOUT_UNDEFINED: return "UNDEFINED";
        default: return "UNKNOWN";
        }
    }

    // 8 cube corners + per-vertex colors identical to depth_test / the D3D12 twin.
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

        // Same dependency order as the other Vulkan demos: render pass -> targets / framebuffer
        // (+ one-time layout transitions) -> geometry -> sampler -> descriptors -> pipelines.
        CreateSceneRenderPass();
        CreateTargets();
        CreateGeometryBuffers();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // --- scene pass: cube -> offscreen RGBA8 render target + D32 depth ---
    VkRenderPass SceneRenderPass() const { return m_sceneRenderPass; }
    VkFramebuffer SceneFramebuffer() const { return m_sceneFramebuffer; }
    VkPipelineLayout ScenePipelineLayout() const { return m_scenePipelineLayout; }
    VkPipeline ScenePipeline() const { return m_scenePipeline; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- display pass (both "display 1" and the final display): offscreen -> back buffer ---
    VkPipelineLayout DisplayPipelineLayout() const { return m_displayPipelineLayout; }
    VkPipeline DisplayPipeline() const { return m_displayPipeline; }
    VkDescriptorSet DisplayDescriptorSet() const { return m_displaySet; }

    // --- compute pass: offscreen storage image (u0) -> in-place tint ---
    VkPipelineLayout ComputePipelineLayout() const { return m_computePipelineLayout; }
    VkPipeline ComputePipeline() const { return m_computePipeline; }
    VkDescriptorSet ComputeDescriptorSet() const { return m_computeSet; }

    // Images the demo records transitions / copies on.
    VkImage OffscreenImage() const { return m_offscreenImage; }
    VkImage CopyTargetImage() const { return m_copyTargetImage; }

    // Records a layout transition on ONE image (COLOR aspect, single mip / single layer). The demo
    // calls this once per [STATE] line — the Vulkan twin of D3D12's Transition() helper that logs
    // and calls ResourceBarrier.
    static void RecordColorTransition(VkCommandBuffer cmd, VkImage image,
                                      VkImageLayout oldLayout, VkImageLayout newLayout,
                                      VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                      VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
        RecordImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, oldLayout, newLayout,
                           srcStage, srcAccess, dstStage, dstAccess);
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: pipelines reference their layouts (and the
        // render pass); the display layout references its descriptor set layout, the compute layout
        // the compute one; the pool owns both sets; the sampler and the two views were written
        // into the descriptor sets; the framebuffer references the attachment views; images free
        // their memory.
        if (m_computePipeline) vkDestroyPipeline(device, m_computePipeline, nullptr);
        if (m_displayPipeline) vkDestroyPipeline(device, m_displayPipeline, nullptr);
        if (m_scenePipeline) vkDestroyPipeline(device, m_scenePipeline, nullptr);
        if (m_computePipelineLayout) vkDestroyPipelineLayout(device, m_computePipelineLayout, nullptr);
        if (m_displayPipelineLayout) vkDestroyPipelineLayout(device, m_displayPipelineLayout, nullptr);
        if (m_scenePipelineLayout) vkDestroyPipelineLayout(device, m_scenePipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // also frees both sets
        if (m_computeSetLayout) vkDestroyDescriptorSetLayout(device, m_computeSetLayout, nullptr);
        if (m_displaySetLayout) vkDestroyDescriptorSetLayout(device, m_displaySetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        if (m_sceneFramebuffer) vkDestroyFramebuffer(device, m_sceneFramebuffer, nullptr);

        if (m_depthView) vkDestroyImageView(device, m_depthView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);

        if (m_offscreenAttachmentView) vkDestroyImageView(device, m_offscreenAttachmentView, nullptr);
        if (m_offscreenSampledView) vkDestroyImageView(device, m_offscreenSampledView, nullptr);
        if (m_offscreenStorageView) vkDestroyImageView(device, m_offscreenStorageView, nullptr);
        if (m_offscreenImage) vkDestroyImage(device, m_offscreenImage, nullptr);
        if (m_offscreenMemory) vkFreeMemory(device, m_offscreenMemory, nullptr);

        if (m_copyTargetImage) vkDestroyImage(device, m_copyTargetImage, nullptr);
        if (m_copyTargetMemory) vkFreeMemory(device, m_copyTargetMemory, nullptr);

        if (m_sceneRenderPass) vkDestroyRenderPass(device, m_sceneRenderPass, nullptr);

        m_computePipeline = VK_NULL_HANDLE;
        m_displayPipeline = VK_NULL_HANDLE;
        m_scenePipeline = VK_NULL_HANDLE;
        m_computePipelineLayout = VK_NULL_HANDLE;
        m_displayPipelineLayout = VK_NULL_HANDLE;
        m_scenePipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_displaySet = VK_NULL_HANDLE;
        m_computeSet = VK_NULL_HANDLE;
        m_computeSetLayout = VK_NULL_HANDLE;
        m_displaySetLayout = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_sceneFramebuffer = VK_NULL_HANDLE;
        m_depthView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        m_offscreenAttachmentView = VK_NULL_HANDLE;
        m_offscreenSampledView = VK_NULL_HANDLE;
        m_offscreenStorageView = VK_NULL_HANDLE;
        m_offscreenImage = VK_NULL_HANDLE;
        m_offscreenMemory = VK_NULL_HANDLE;
        m_copyTargetImage = VK_NULL_HANDLE;
        m_copyTargetMemory = VK_NULL_HANDLE;
        m_sceneRenderPass = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. Scene render pass: offscreen R8G8B8A8_UNORM color attachment + D32_SFLOAT depth.
    //    Color initialLayout and finalLayout are BOTH COLOR_ATTACHMENT_OPTIMAL (the explicit
    //    barriers in ResourceStatesDemo.h move the image to its other layouts and bring it back
    //    at the end of the frame); depth is DEPTH_STENCIL_ATTACHMENT_OPTIMAL throughout.
    // =======================================================================
    void CreateSceneRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = kOffscreenFormat;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearRenderTargetView(offscreenRtv, kClearColor)
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // the result is sampled/copied/tinted later in the frame
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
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

        // Same pair of dependencies as every other single-pass demo: the pass's color/depth writes
        // wait for COLOR_ATTACHMENT_OUTPUT / fragment tests, and on exit they are made visible to
        // FRAGMENT_SHADER reads and COLOR_ATTACHMENT_OUTPUT writes (the explicit barriers after
        // vkCmdEndRenderPass then perform the layout transitions the render pass cannot do).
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
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_sceneRenderPass));
    }

    // =======================================================================
    // 2. Images: offscreen (RT + SRV + UAV + transfer src; 3 views), copyTarget (transfer dst GBR
    //    only, no view), depth (DEPTH view) — the scene framebuffer and the one-time layout
    //    transitions to each image's starting layout (D3D12 creation states).
    // =======================================================================
    void CreateTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- offscreen: R8G8B8A8_UNORM, COLOR_ATTACHMENT | SAMPLED | TRANSFER_SRC | STORAGE ---
        {
            VkImageCreateInfo imageInfo{};
            imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            imageInfo.imageType = VK_IMAGE_TYPE_2D;
            imageInfo.format = kOffscreenFormat;
            imageInfo.extent = {extent.width, extent.height, 1};
            imageInfo.mipLevels = 1;
            imageInfo.arrayLayers = 1;
            imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            // Every role the demo cycles this one image through: render target, sampled texture
            // (display), storage image (compute, in place) and copy source (vkCmdCopyImage).
            imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_offscreenImage));

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, m_offscreenImage, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_offscreenMemory));
            VK_CHECK(vkBindImageMemory(device, m_offscreenImage, m_offscreenMemory, 0));

            // Three views over the one image (D3D12: RTV + SRV + UAV descriptors). Same format and
            // aspect; kept as separate objects so the code reads like the D3D12 twin (one view per
            // role) and so a later change to one role cannot affect the others.
            auto makeOffscreenView = [device](VkImage image, VkImageView& outView) {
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
            makeOffscreenView(m_offscreenImage, m_offscreenAttachmentView); // scene framebuffer ("RTV")
            makeOffscreenView(m_offscreenImage, m_offscreenSampledView);    // display set binding 0 ("SRV")
            makeOffscreenView(m_offscreenImage, m_offscreenStorageView);    // compute set binding 0 ("UAV")
        }

        // --- copyTarget: R8G8B8A8_UNORM, TRANSFER_DST only; never rendered to or sampled, so its
        //     layout is moved once to TRANSFER_DST_OPTIMAL and never changes (D3D12: COPY_DEST) ---
        {
            VkImageCreateInfo imageInfo{};
            imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            imageInfo.imageType = VK_IMAGE_TYPE_2D;
            imageInfo.format = kCopyTargetFormat;
            imageInfo.extent = {extent.width, extent.height, 1};
            imageInfo.mipLevels = 1;
            imageInfo.arrayLayers = 1;
            imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT; // only vkCmdCopyImage writes it
            imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_copyTargetImage));

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, m_copyTargetImage, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_copyTargetMemory));
            VK_CHECK(vkBindImageMemory(device, m_copyTargetImage, m_copyTargetMemory, 0));
        }

        // --- depth: D32_SFLOAT, depth attachment only (never sampled or copied) ---
        {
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

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, m_depthImage, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_depthMemory));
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

        // --- the scene framebuffer: attachment order = render pass indices {0 = offscreen, 1 = depth} ---
        {
            const VkImageView attachments[2] = {m_offscreenAttachmentView, m_depthView};
            VkFramebufferCreateInfo fbInfo{};
            fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbInfo.renderPass = m_sceneRenderPass;
            fbInfo.attachmentCount = 2;
            fbInfo.pAttachments = attachments;
            fbInfo.width = extent.width;
            fbInfo.height = extent.height;
            fbInfo.layers = 1;
            VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_sceneFramebuffer));
        }

        // --- one-time layout transitions: UNDEFINED -> the starting layout of each image ---
        // offscreen -> COLOR_ATTACHMENT_OPTIMAL (the scene render pass's initialLayout; D3D12 created
        // it in RENDER_TARGET), copyTarget -> TRANSFER_DST_OPTIMAL (D3D12 created it in COPY_DEST),
        // depth -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL (D3D12 created it in DEPTH_WRITE). One-shot
        // command buffer + queue wait, same helper pattern as the other Vulkan demos.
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

        // Layout only (no data is written or read yet): srcStage TOP_OF_PIPE / access 0.
        RecordImageBarrier(initCmd, m_offscreenImage, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        RecordImageBarrier(initCmd, m_copyTargetImage, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        RecordImageBarrier(initCmd, m_depthImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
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

        LOG_INFO("[ResourceStates] offscreen %ux%u R8G8B8A8_UNORM (RT+UAV+sampled+transfer src, initial COLOR_ATTACHMENT_OPTIMAL), "
                 "copyTarget R8G8B8A8_UNORM (TRANSFER_DST_OPTIMAL), depth D32_SFLOAT (DEPTH_STENCIL_ATTACHMENT_OPTIMAL); "
                 "attachment/sampled/storage views + depth view, POINT+CLAMP sampler",
                 extent.width, extent.height);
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
    // 4. Display sampler: POINT min/mag, POINT mipmap, CLAMP_TO_EDGE on U/V/W — the twin of
    //    D3D12's static sampler s0 (D3D12_FILTER_MIN_MAG_MIP_POINT, CLAMP x3, MaxAnisotropy 1,
    //    ComparisonFunc NEVER, MinLOD 0, MaxLOD D3D12_FLOAT32_MAX, border OPAQUE_BLACK).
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
    // 5. Descriptor set layouts, pool and two sets:
    //      display set (set 0): binding 0 SAMPLED_IMAGE FRAGMENT (gSource/t0)
    //                           binding 1 SAMPLER       FRAGMENT (gSampler/s0)
    //      compute set (set 0): binding 0 STORAGE_IMAGE COMPUTE  (gTarget/u0)
    //    Two sets because the same offscreen image is a sampled image in one pass and a storage
    //    image in the other, with different descriptor types and different imageLayout fields
    //    (SHADER_READ_ONLY_OPTIMAL vs GENERAL). D3D12 mirrors this with two descriptor-table root
    //    parameters pointing at different descriptors (heap index 0 SRV / index 1 UAV).
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        // display set layout: binding 0 SAMPLED_IMAGE + binding 1 SAMPLER, FRAGMENT stage
        VkDescriptorSetLayoutBinding displayBindings[2]{};
        displayBindings[0].binding = 0;
        displayBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        displayBindings[0].descriptorCount = 1;
        displayBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        displayBindings[1].binding = 1;
        displayBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        displayBindings[1].descriptorCount = 1;
        displayBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo displayLayoutInfo{};
        displayLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        displayLayoutInfo.bindingCount = 2;
        displayLayoutInfo.pBindings = displayBindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &displayLayoutInfo, nullptr, &m_displaySetLayout));

        // compute set layout: binding 0 STORAGE_IMAGE, COMPUTE stage
        VkDescriptorSetLayoutBinding computeBinding{};
        computeBinding.binding = 0;
        computeBinding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        computeBinding.descriptorCount = 1;
        computeBinding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo computeLayoutInfo{};
        computeLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        computeLayoutInfo.bindingCount = 1;
        computeLayoutInfo.pBindings = &computeBinding;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &computeLayoutInfo, nullptr, &m_computeSetLayout));

        // One pool holds both sets: 1 SAMPLED_IMAGE + 1 SAMPLER + 1 STORAGE_IMAGE, maxSets = 2.
        VkDescriptorPoolSize poolSizes[3]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        poolSizes[0].descriptorCount = 1;
        poolSizes[1].type = VK_DESCRIPTOR_TYPE_SAMPLER;
        poolSizes[1].descriptorCount = 1;
        poolSizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        poolSizes[2].descriptorCount = 1;
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 2;
        poolInfo.poolSizeCount = 3;
        poolInfo.pPoolSizes = poolSizes;
        VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_descriptorPool));

        // Allocate the two sets: display (m_displaySetLayout) and compute (m_computeSetLayout).
        VkDescriptorSetAllocateInfo displayAlloc{};
        displayAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        displayAlloc.descriptorPool = m_descriptorPool;
        displayAlloc.descriptorSetCount = 1;
        displayAlloc.pSetLayouts = &m_displaySetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &displayAlloc, &m_displaySet));

        VkDescriptorSetAllocateInfo computeAlloc{};
        computeAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        computeAlloc.descriptorPool = m_descriptorPool;
        computeAlloc.descriptorSetCount = 1;
        computeAlloc.pSetLayouts = &m_computeSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &computeAlloc, &m_computeSet));

        // display set: t0 = the sampled view of offscreen (layout SHADER_READ_ONLY_OPTIMAL — the
        // layout the image has while the display pass samples it), s0 = POINT+CLAMP sampler.
        VkDescriptorImageInfo sampledInfo{};
        sampledInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
        sampledInfo.imageView = m_offscreenSampledView;
        sampledInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // imageView / imageLayout ignored for SAMPLER
        VkWriteDescriptorSet displayWrites[2]{};
        displayWrites[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        displayWrites[0].dstSet = m_displaySet;
        displayWrites[0].dstBinding = 0;
        displayWrites[0].descriptorCount = 1;
        displayWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        displayWrites[0].pImageInfo = &sampledInfo;
        displayWrites[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        displayWrites[1].dstSet = m_displaySet;
        displayWrites[1].dstBinding = 1;
        displayWrites[1].descriptorCount = 1;
        displayWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        displayWrites[1].pImageInfo = &samplerInfo;
        vkUpdateDescriptorSets(device, 2, displayWrites, 0, nullptr);

        // compute set: u0 = the storage view of offscreen, imageLayout GENERAL — the layout the
        // image has while the compute shader reads/writes it in place (VK_IMAGE_LAYOUT_GENERAL is
        // the only layout a storage image may be bound in without the format-list features).
        VkDescriptorImageInfo storageInfo{};
        storageInfo.sampler = VK_NULL_HANDLE;
        storageInfo.imageView = m_offscreenStorageView;
        storageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet computeWrite{};
        computeWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        computeWrite.dstSet = m_computeSet;
        computeWrite.dstBinding = 0;
        computeWrite.descriptorCount = 1;
        computeWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        computeWrite.pImageInfo = &storageInfo;
        vkUpdateDescriptorSets(device, 1, &computeWrite, 0, nullptr);
    }

    // =======================================================================
    // 6. Three pipelines, one per pass.
    //    scene   : m_sceneRenderPass; VertexPC input (binding 0, stride 24, locations 0/1); push
    //              constants 64 B VERTEX only (b0 {mvp}); BACK + CCW; LESS depth test/write; one
    //              blend attachment disabled.
    //    display : VkContext's own RenderPass() (swap chain format, CLEAR, final PRESENT_SRC_KHR);
    //              EMPTY vertex input (SV_VertexID fullscreen triangle); cull NONE; depth OFF;
    //              layout = display set layout, no push constants.
    //    compute : vkCreateComputePipelines; layout = compute set layout + push constants 8 B COMPUTE.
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

        // Shared state used by both graphics pipelines -------------------------
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // Viewport with NEGATIVE height (same Y flip as every other Vulkan demo in this repository):
        // it makes the offscreen render target match D3D12 top-left orientation, so the copy, the
        // compute tint (texel-by-texel) and both display passes all line up without any UV flip.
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

        // -------- scene pipeline: cube -> offscreen R8G8B8A8_UNORM + D32 depth --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.ps.spv");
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

            // Vertex input: binding 0, stride 24 (common::VertexPC), locations 0 = POSITION @ 0,
            // 1 = COLOR @ 12 (D3D12: common::VertexPCInputLayout()).
            const VkVertexInputBindingDescription binding =
                common::VertexBindingDescription(sizeof(common::VertexPC));
            const auto attributes = common::VertexPCAttributes();
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 1;
            vertexInput.pVertexBindingDescriptions = &binding;
            vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
            vertexInput.pVertexAttributeDescriptions = attributes.data();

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

            // Scene pipeline layout = D3D12 scene root signature: push constants only (64 B {mvp},
            // VERTEX stage), no descriptor sets.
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
            info.renderPass = m_sceneRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_scenePipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- display pipeline: fullscreen triangle samples offscreen -> back buffer --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.ps.spv");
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
            // triangle (D3D12: InputLayout = {nullptr, 0}).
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
            raster.cullMode = VK_CULL_MODE_NONE; // D3D12: D3D12_CULL_MODE_NONE
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            // No depth buffer in the display pass at all (VkContext's render pass has no depth
            // attachment; D3D12: DSVFormat = UNKNOWN, DepthEnable = FALSE).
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

            // Display pipeline layout = D3D12 display root signature: descriptor set 0 (one sampled
            // image + one sampler), NO push constants.
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_displaySetLayout;
            layoutInfo.pushConstantRangeCount = 0;
            layoutInfo.pPushConstantRanges = nullptr;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_displayPipelineLayout));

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
            info.layout = m_displayPipelineLayout;
            // VkContext's own render pass: color attachment = swap chain format, loadOp CLEAR,
            // initialLayout UNDEFINED, finalLayout PRESENT_SRC_KHR — reused for BOTH display passes
            // of the frame (display 1 before the copy/compute, and the final display after them).
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_displayPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- compute pipeline: 8x8 groups tint the offscreen image in place (u0) --------
        {
            const auto csCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_compute.cs.spv");
            VkShaderModule cs = makeShaderModule(csCode);

            // Compute pipeline layout = D3D12 compute root signature: descriptor set 0 (one storage
            // image) + push constants 8 B {uint width; uint height} visible to COMPUTE only.
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(ComputeParams);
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
            info.stage.pName = "main"; // dxc keeps the HLSL entry CSMain under the SPIR-V name "main"
            info.layout = m_computePipelineLayout;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_computePipeline));

            vkDestroyShaderModule(device, cs, nullptr);
        }

        LOG_INFO("VkPipeline created (scene -> offscreen R8G8B8A8_UNORM + D32_SFLOAT depth; "
                 "display -> back buffer, 1 sampled image + POINT/CLAMP sampler; "
                 "compute -> storage image, 8x8 groups)");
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
    // one mip level / array layer of the given aspect.
    static void RecordImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspectMask,
                                   VkImageLayout oldLayout, VkImageLayout newLayout,
                                   VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                   VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = aspectMask;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    // Scene pass: render pass, framebuffer (offscreen attachment view + depth view).
    VkRenderPass m_sceneRenderPass = VK_NULL_HANDLE;
    VkFramebuffer m_sceneFramebuffer = VK_NULL_HANDLE;

    // Offscreen image (RT + SRV + UAV + transfer src) and its three role views.
    VkImage m_offscreenImage = VK_NULL_HANDLE;
    VkDeviceMemory m_offscreenMemory = VK_NULL_HANDLE;
    VkImageView m_offscreenAttachmentView = VK_NULL_HANDLE;
    VkImageView m_offscreenSampledView = VK_NULL_HANDLE;
    VkImageView m_offscreenStorageView = VK_NULL_HANDLE;

    // Copy destination image (transfer dst only, stays TRANSFER_DST_OPTIMAL forever; no view).
    VkImage m_copyTargetImage = VK_NULL_HANDLE;
    VkDeviceMemory m_copyTargetMemory = VK_NULL_HANDLE;

    // Depth attachment (stays DEPTH_STENCIL_ATTACHMENT_OPTIMAL forever).
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;

    // Scene cube geometry.
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // Display sampler + display set (t0 sampled image + s0 sampler) and compute set (u0 storage image).
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_displaySetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_displaySet = VK_NULL_HANDLE;
    VkDescriptorSet m_computeSet = VK_NULL_HANDLE;

    // Three pipelines, one per pass.
    VkPipelineLayout m_scenePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_scenePipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_displayPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_displayPipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_computePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_computePipeline = VK_NULL_HANDLE;
};

} // namespace demo