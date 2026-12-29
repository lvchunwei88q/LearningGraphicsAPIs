// ---------------------------------------------------------------------------
// [Deferred MRT] Vulkan resources — creation and one-time setup
//
// Split from DeferredMrtDemo.h (same pattern as RenderToTextureResources.h and the D3D12 twin's
// DeferredMrtResources.h): this file owns everything created once in Init():
//   1. G-buffer render pass: THREE attachments in index order:
//        index 0  albedo : R8G8B8A8_UNORM,       CLEAR + STORE, COLOR_ATTACHMENT_OPTIMAL
//        index 1  normal : R16G16B16A16_SFLOAT,  CLEAR + STORE, COLOR_ATTACHMENT_OPTIMAL
//        index 2  depth  : D32_SFLOAT,           CLEAR + STORE, DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//      The depth attachment uses storeOp STORE (unlike depth_test / render_to_texture where the
//      depth was never read again): pass 2 samples the depth image, so its contents must survive
//      the end of pass 1.
//      The color attachments start and end in COLOR_ATTACHMENT_OPTIMAL: the explicit pipeline
//      barriers in DeferredMrtDemo.h move them to/from SHADER_READ_ONLY_OPTIMAL (D3D12:
//      RENDER_TARGET <-> PIXEL_SHADER_RESOURCE). The depth attachment starts and ends in
//      DEPTH_STENCIL_ATTACHMENT_OPTIMAL and the same explicit barriers move it to/from
//      SHADER_READ_ONLY_OPTIMAL (D3D12: DEPTH_WRITE <-> PIXEL_SHADER_RESOURCE).
//   2. G-buffer images (extent = swap chain extent, usage COLOR_ATTACHMENT_BIT | SAMPLED_BIT for
//      the two color images, DEPTH_STENCIL_ATTACHMENT_BIT | SAMPLED_BIT for depth) with TWO
//      VkImageViews over each single image, exactly like the D3D12 twin (RTV + SRV / DSV + SRV):
//        * m_colorAttachmentViews[i] — bound in the G-buffer framebuffer (the "RTV")
//        * m_colorSampledViews[i]    — written into the lighting descriptor set binding i (the "SRV")
//        * m_depthAttachmentView     — bound in the G-buffer framebuffer (the "DSV", aspect DEPTH)
//        * m_depthSampledView        — written into the lighting descriptor set binding 2 (the "SRV":
//                                      D3D12 uses a DXGI_FORMAT_R32_FLOAT view of the D32_FLOAT
//                                      texture; Vulkan keeps VK_FORMAT_D32_SFLOAT with aspect DEPTH
//                                      and sampling returns the depth in the .r component, which is
//                                      what `Texture2D<float> gDepth` reads)
//      Every image is moved once in Init from UNDEFINED to its render-pass layout (one-shot
//      command buffer) because the render pass declares those as initialLayout (D3D12: resources
//      created in RENDER_TARGET / DEPTH_WRITE state).
//      Framebuffer: {albedo view, normal view, depth view} = render pass indices {0, 1, 2}.
//   3. Cube geometry: 8 x common::VertexPC (192 bytes) + 36 uint16 indices (72 bytes) in
//      host-visible coherent buffers, verbatim copy of the D3D12 side (depth_test's cube).
//   4. Lighting sampler: POINT + CLAMP (VK_FILTER_NEAREST min/mag, NEAREST mipmap, CLAMP_TO_EDGE on
//      U/V/W, no anisotropy, no comparison, minLod 0, maxLod FLT_MAX).
//      D3D12 counterpart: static sampler s0 in the lighting root signature (no sampler heap).
//   5. Lighting descriptor set (set 0):
//        binding 0: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (gAlbedo, t0)  stage FRAGMENT
//        binding 1: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (gNormal, t1)  stage FRAGMENT
//        binding 2: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (gDepth,  t2)  stage FRAGMENT
//        binding 3: VK_DESCRIPTOR_TYPE_SAMPLER       (gSampler, s0) stage FRAGMENT
//      D3D12 counterpart: t0..t2 SRV descriptor table in a shader-visible heap + static sampler s0.
//   6. TWO pipelines, one per pass:
//        gbuffer  -> G-buffer render pass (2 color attachments + depth), VertexPC input
//                    (binding 0, stride 24, locations 0/1), push constants 128 B {mvp, world}
//                    VERTEX | FRAGMENT (b0), BACK culling + VK_FRONT_FACE_COUNTER_CLOCKWISE + LESS
//                    depth test/write, 2 color-blend attachments (both blending OFF, RGBA write),
//                    pipeline layout has ZERO descriptor sets.
//        lighting -> VkContext's own color-only render pass (swap chain format, CLEAR, final
//                    PRESENT_SRC_KHR); EMPTY vertex input (SV_VertexID only), cull NONE, depth test
//                    OFF, descriptor set 0 bound, no push constants.
//
// Lifetime: created once in Init() for the fixed 1280x720 window and released in Shutdown()
// after WaitIdle().
//
// Mapping table (D3D12 <-> Vulkan):
//   2 RTVs + SV_Target0/1                            <-> 2 color attachments + MRT subpass
//   DXGI_FORMAT_R16G16B16A16_FLOAT normal target     <-> VK_FORMAT_R16G16B16A16_SFLOAT attachment
//   DSV (D32_FLOAT) + DEPTH_WRITE                    <-> depth attachment, aspect DEPTH
//   R32_FLOAT SRV over the D32_FLOAT depth           <-> VkImageView (D32_SFLOAT, aspect DEPTH) bound as SAMPLED_IMAGE
//   RENDER_TARGET -> PIXEL_SHADER_RESOURCE           <-> COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   DEPTH_WRITE -> PIXEL_SHADER_RESOURCE             <-> DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   t0..t2 SRV table + static sampler s0 POINT/CLAMP<-> set 0 bindings 0..2 SAMPLED_IMAGE + binding 3 SAMPLER
//   b0 root constants 128 B (mvp + world)            <-> push constants 128 B, VERTEX | FRAGMENT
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

// Push constant block: must match `ConstantBuffer<FrameData> Frame : register(b0)` in
// shaders/deferred_mrt_gbuffer.hlsl (128 bytes = mvp + world). D3D12 passes the same 128 bytes as
// b0 root constants visible to VERTEX | PIXEL.
struct FrameData {
    common::float4x4 mvp;   // world * view * projection
    common::float4x4 world; // pure rotation; PSMain rotates the reconstructed face normal with it
};
static_assert(sizeof(FrameData) == 128, "FrameData must be 128 bytes (matches HLSL float4x4 mvp + world)");

class DeferredMrtResources {
public:
    static constexpr VkFormat kAlbedoFormat = VK_FORMAT_R8G8B8A8_UNORM;        // RT0 albedo
    static constexpr VkFormat kNormalFormat = VK_FORMAT_R16G16B16A16_SFLOAT;   // RT1 encoded world normal
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;             // depth (sampled as D32 view)
    static constexpr uint32_t kGbufferTargetCount = 2; // albedo + normal (plus the depth attachment)
    static constexpr uint32_t kCubeIndexCount = 36;    // 6 faces * 2 triangles * 3 indices

    // G-buffer clear values (must match the D3D12 twin's ClearRenderTargetView / ClearDepthStencilView):
    //   albedo   : background (0.08, 0.10, 0.14, 1.0)
    //   normal   : encoded +Z (0, 0, 1, 1), so background pixels still have a valid unit normal
    //   depth    : 1.0 (far)
    static constexpr float kAlbedoClear[4] = {0.08f, 0.10f, 0.14f, 1.0f};
    static constexpr float kNormalClear[4] = {0.0f, 0.0f, 1.0f, 1.0f};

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

        // Same dependency order as the other Vulkan demos: render pass -> G-buffer targets /
        // framebuffer (+ one-time layout transitions) -> geometry -> sampler -> descriptors -> pipelines.
        CreateGbufferRenderPass();
        CreateGbufferTargets();
        CreateGeometryBuffers();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // --- G-buffer pass (pass 1: cube -> albedo + normal MRT + depth) ---
    VkRenderPass GbufferRenderPass() const { return m_gbufferRenderPass; }
    VkFramebuffer GbufferFramebuffer() const { return m_gbufferFramebuffer; }
    VkPipelineLayout GbufferPipelineLayout() const { return m_gbufferPipelineLayout; }
    VkPipeline GbufferPipeline() const { return m_gbufferPipeline; }
    VkImage GbufferColorImage(uint32_t index) const { return m_colorImages[index]; }
    VkImage GbufferDepthImage() const { return m_depthImage; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- lighting pass (pass 2: G-buffer sampled images + depth -> back buffer) ---
    VkPipelineLayout LightingPipelineLayout() const { return m_lightingPipelineLayout; }
    VkPipeline LightingPipeline() const { return m_lightingPipeline; }
    VkDescriptorSet LightingDescriptorSet() const { return m_descriptorSet; }

    // Records a layout transition on a G-buffer color image (COLOR_ATTACHMENT_OPTIMAL <->
    // SHADER_READ_ONLY_OPTIMAL). DeferredMrtDemo.h calls this for the albedo and normal images
    // after the G-buffer pass and again after the lighting pass — the Vulkan twin of D3D12's
    // two RENDER_TARGET <-> PIXEL_SHADER_RESOURCE ResourceBarrier pairs.
    void RecordColorBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                            VkImageLayout newLayout, VkPipelineStageFlags srcStage,
                            VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                            VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, oldLayout, newLayout, srcStage,
                           srcAccess, dstStage, dstAccess);
    }

    // Records a layout transition on the G-buffer depth image (DEPTH_STENCIL_ATTACHMENT_OPTIMAL <->
    // SHADER_READ_ONLY_OPTIMAL). The barrier covers the DEPTH aspect only — the same subresource the
    // DSV writes and the sampled view reads — the Vulkan twin of D3D12's DEPTH_WRITE <->
    // PIXEL_SHADER_RESOURCE transition on the depth resource.
    void RecordDepthBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                            VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_depthImage, VK_IMAGE_ASPECT_DEPTH_BIT, oldLayout, newLayout,
                           srcStage, srcAccess, dstStage, dstAccess);
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: pipelines reference their layouts (and the
        // render pass); the lighting layout references the descriptor set layout; the pool owns the
        // descriptor set; the sampler and the three sampled views were written into the descriptor;
        // the framebuffer references the attachment views; images free their memory.
        if (m_lightingPipeline) vkDestroyPipeline(device, m_lightingPipeline, nullptr);
        if (m_gbufferPipeline) vkDestroyPipeline(device, m_gbufferPipeline, nullptr);
        if (m_lightingPipelineLayout) vkDestroyPipelineLayout(device, m_lightingPipelineLayout, nullptr);
        if (m_gbufferPipelineLayout) vkDestroyPipelineLayout(device, m_gbufferPipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // also frees the set
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        if (m_gbufferFramebuffer) vkDestroyFramebuffer(device, m_gbufferFramebuffer, nullptr);
        if (m_depthAttachmentView) vkDestroyImageView(device, m_depthAttachmentView, nullptr);
        if (m_depthSampledView) vkDestroyImageView(device, m_depthSampledView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            if (m_colorAttachmentViews[i]) vkDestroyImageView(device, m_colorAttachmentViews[i], nullptr);
            if (m_colorSampledViews[i]) vkDestroyImageView(device, m_colorSampledViews[i], nullptr);
            if (m_colorImages[i]) vkDestroyImage(device, m_colorImages[i], nullptr);
            if (m_colorMemories[i]) vkFreeMemory(device, m_colorMemories[i], nullptr);
        }
        if (m_gbufferRenderPass) vkDestroyRenderPass(device, m_gbufferRenderPass, nullptr);

        m_lightingPipeline = VK_NULL_HANDLE;
        m_gbufferPipeline = VK_NULL_HANDLE;
        m_lightingPipelineLayout = VK_NULL_HANDLE;
        m_gbufferPipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_gbufferFramebuffer = VK_NULL_HANDLE;
        m_depthAttachmentView = VK_NULL_HANDLE;
        m_depthSampledView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            m_colorAttachmentViews[i] = VK_NULL_HANDLE;
            m_colorSampledViews[i] = VK_NULL_HANDLE;
            m_colorImages[i] = VK_NULL_HANDLE;
            m_colorMemories[i] = VK_NULL_HANDLE;
        }
        m_gbufferRenderPass = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. G-buffer render pass: THREE attachments — albedo (RGBA8, CLEAR + STORE), normal
    //    (RGBA16F, CLEAR + STORE) and depth (D32_SFLOAT, CLEAR + STORE).
    //    Color attachment initialLayout and finalLayout are BOTH COLOR_ATTACHMENT_OPTIMAL: the
    //    explicit vkCmdPipelineBarrier calls in DeferredMrtDemo.h move the images to
    //    SHADER_READ_ONLY_OPTIMAL after the G-buffer pass and back to COLOR_ATTACHMENT_OPTIMAL
    //    after the lighting pass (D3D12 spells the same two transitions RENDER_TARGET ->
    //    PIXEL_SHADER_RESOURCE -> RENDER_TARGET). Same reasoning as render_to_texture's color target:
    //    the layout the image actually has after the pass is exactly the oldLayout the barrier
    //    names, and the barrier's srcAccessMask (COLOR_ATTACHMENT_WRITE) matches the writes.
    //    Depth attachment initialLayout and finalLayout are BOTH
    //    DEPTH_STENCIL_ATTACHMENT_OPTIMAL for the same reason: the explicit barrier after pass 1
    //    moves it to SHADER_READ_ONLY_OPTIMAL for sampling, and the barrier after pass 2 moves it
    //    back so the next frame's pass 1 sees the layout it promises (D3D12: DEPTH_WRITE).
    //    All three images are moved once UNDEFINED -> their render-pass layout in
    //    CreateGbufferTargets() so the first pass begins in the layout its initialLayout promises
    //    (D3D12: resources created in RENDER_TARGET / DEPTH_WRITE state).
    // =======================================================================
    void CreateGbufferRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription colorAttachments[kGbufferTargetCount]{};
        colorAttachments[0].format = kAlbedoFormat;
        colorAttachments[1].format = kNormalFormat;
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            VkAttachmentDescription& color = colorAttachments[i];
            color.samples = VK_SAMPLE_COUNT_1_BIT;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearRenderTargetView(kAlbedoClear / kNormalClear)
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // keep the result: pass 2 samples these images
            color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // keep the result: pass 2 samples it as gDepth (t2)
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colorRefs[kGbufferTargetCount]{};
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            colorRefs[i].attachment = i; // render pass index = framebuffer index = m_color*Views[i]
            colorRefs[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }

        VkAttachmentReference depthRef{};
        depthRef.attachment = kGbufferTargetCount; // index 2
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // MRT subpass: pColorAttachments points to TWO references; PS SV_Target0 -> index 0 (albedo),
        // SV_Target1 -> index 1 (normal). D3D12 counterpart: OMSetRenderTargets(2, {albedo, normal}).
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = kGbufferTargetCount;
        subpass.pColorAttachments = colorRefs;
        subpass.pDepthStencilAttachment = &depthRef;

        // Two dependencies, same pair as render_to_texture plus the depth-write bits:
        //   external -> subpass 0 : the pass's color and depth writes wait for
        //                           COLOR_ATTACHMENT_OUTPUT / fragment tests and for the layout
        //                           transitions of the attachments into their attachment layouts.
        //   subpass 0 -> external : every color/depth write of the pass (including the depth writes
        //                           in LATE_FRAGMENT_TESTS, which pass 2 reads as a sampled image) is
        //                           made visible to the FRAGMENT_SHADER read and to the next frame's
        //                           COLOR_ATTACHMENT_OUTPUT writes, which is what the manual barriers
        //                           after vkCmdEndRenderPass then transition.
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

        const VkAttachmentDescription attachments[kGbufferTargetCount + 1] = {
            colorAttachments[0], colorAttachments[1], depth};
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = kGbufferTargetCount + 1;
        info.pAttachments = attachments;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 2;
        info.pDependencies = dependencies;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_gbufferRenderPass));
    }

    // =======================================================================
    // 2. G-buffer images (albedo + normal + depth), two views over each image, the single
    //    framebuffer and the one-time layout transitions to the render-pass layouts.
    // =======================================================================
    void CreateGbufferTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- albedo + normal color images: COLOR_ATTACHMENT_BIT | SAMPLED_BIT ---
        const VkFormat colorFormats[kGbufferTargetCount] = {kAlbedoFormat, kNormalFormat};
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            VkImageCreateInfo colorInfo{};
            colorInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            colorInfo.imageType = VK_IMAGE_TYPE_2D;
            colorInfo.format = colorFormats[i];
            colorInfo.extent = {extent.width, extent.height, 1};
            colorInfo.mipLevels = 1;
            colorInfo.arrayLayers = 1;
            colorInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            colorInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            colorInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            colorInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            colorInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(device, &colorInfo, nullptr, &m_colorImages[i]));

            VkMemoryRequirements colorRequirements{};
            vkGetImageMemoryRequirements(device, m_colorImages[i], &colorRequirements);
            VkMemoryAllocateInfo colorAlloc{};
            colorAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            colorAlloc.allocationSize = colorRequirements.size;
            colorAlloc.memoryTypeIndex = FindMemoryType(physical, colorRequirements.memoryTypeBits,
                                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &colorAlloc, nullptr, &m_colorMemories[i]));
            VK_CHECK(vkBindImageMemory(device, m_colorImages[i], m_colorMemories[i], 0));

            // Two views over the one image (D3D12: RTV + SRV). Same format/aspect/level; kept as
            // two separate objects so the code reads like the D3D12 twin (view for the attachment,
            // view for the descriptor) and so either can later change independently.
            auto makeColorView = [device, &colorFormats, i](VkImage image, VkImageView& outView) {
                VkImageViewCreateInfo viewInfo{};
                viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                viewInfo.image = image;
                viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
                viewInfo.format = colorFormats[i];
                viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                viewInfo.subresourceRange.baseMipLevel = 0;
                viewInfo.subresourceRange.levelCount = 1;
                viewInfo.subresourceRange.baseArrayLayer = 0;
                viewInfo.subresourceRange.layerCount = 1;
                VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
            };
            makeColorView(m_colorImages[i], m_colorAttachmentViews[i]);
            makeColorView(m_colorImages[i], m_colorSampledViews[i]);
        }

        // --- depth image: D32_SFLOAT, depth attachment + sampled (the sampling view is the same
        //     D32_SFLOAT / DEPTH-aspect view; sampling returns the depth in .r) ---
        VkImageCreateInfo depthInfo{};
        depthInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthInfo.imageType = VK_IMAGE_TYPE_2D;
        depthInfo.format = kDepthFormat;
        depthInfo.extent = {extent.width, extent.height, 1};
        depthInfo.mipLevels = 1;
        depthInfo.arrayLayers = 1;
        depthInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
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

        auto makeDepthView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kDepthFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeDepthView(m_depthImage, m_depthAttachmentView); // framebuffer attachment ("DSV")
        makeDepthView(m_depthImage, m_depthSampledView);    // lighting descriptor binding 2 ("SRV")

        // --- the single G-buffer framebuffer: attachment order = render pass indices {0, 1, 2} ---
        const VkImageView attachments[kGbufferTargetCount + 1] = {
            m_colorAttachmentViews[0], m_colorAttachmentViews[1], m_depthAttachmentView};
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_gbufferRenderPass;
        fbInfo.attachmentCount = kGbufferTargetCount + 1;
        fbInfo.pAttachments = attachments;
        fbInfo.width = extent.width;
        fbInfo.height = extent.height;
        fbInfo.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_gbufferFramebuffer));

        // --- one-time layout transitions: UNDEFINED -> the render pass's initialLayout ---
        // The G-buffer render pass declares initialLayout = COLOR_ATTACHMENT_OPTIMAL for the color
        // attachments and DEPTH_STENCIL_ATTACHMENT_OPTIMAL for depth, so before the first pass
        // every image must actually be in that layout. D3D12 gets this for free by creating the
        // resources in RENDER_TARGET / DEPTH_WRITE state; Vulkan images always start in UNDEFINED
        // and need explicit barriers. One-shot command buffer + queue wait, same helper pattern as
        // the texture upload in texture_sampling / render_to_texture.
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
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            RecordImageBarrier(initCmd, m_colorImages[i], VK_IMAGE_ASPECT_COLOR_BIT,
                               VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        }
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

        LOG_INFO("[DeferredMRT] G-buffer %ux%u albedo R8G8B8A8_UNORM + normal R16G16B16A16_SFLOAT + D32_SFLOAT depth ready "
                 "(VkImage COLOR_ATTACHMENT|DEPTH_STENCIL_ATTACHMENT + SAMPLED; attachment + sampled views); "
                 "lighting sampler POINT+CLAMP",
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
    // 4. Lighting sampler: POINT min/mag, POINT mipmap, CLAMP_TO_EDGE on U/V/W.
    //    D3D12 bakes the same thing into its lighting root signature as a static sampler
    //    (D3D12_FILTER_MIN_MAG_MIP_POINT, CLAMP on U/V/W, MaxAnisotropy 1, COMPARISON_FUNC_NEVER,
    //    LOD bias 0, MinLOD 0, MaxLOD = D3D12_FLOAT32_MAX, BORDER_COLOR_OPAQUE_BLACK).
    //    Why POINT + CLAMP: pass 2 is a 1:1 1280x720 fullscreen lookup of 1280x720 G-buffer texels
    //    (one screen pixel = one texel center), nearest filtering reproduces the rendered texels
    //    exactly, and CLAMP keeps the fullscreen triangle's uv outside [0, 1] on the border.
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
    // 5. Descriptor set layout + pool + set for the lighting pass:
    //      binding 0: SAMPLED_IMAGE (gAlbedo, t0)   FRAGMENT
    //      binding 1: SAMPLED_IMAGE (gNormal, t1)   FRAGMENT
    //      binding 2: SAMPLED_IMAGE (gDepth,  t2)   FRAGMENT
    //      binding 3: SAMPLER       (gSampler, s0)  FRAGMENT
    //    Same separate SAMPLED_IMAGE / SAMPLER bindings as render_to_texture (deferred_mrt_lighting.hlsl
    //    declares three textures + one sampler, and dxc emits OpTypeImage / OpTypeSampler variables
    //    at [[vk::binding(0..2, 0)]] / [[vk::binding(3, 0)]]).
    //    D3D12 counterpart: t0..t2 SRV descriptors in a shader-visible table + static sampler s0.
    //    Written ONCE in Init (the G-buffer views and the sampler never change) and bound per
    //    frame with vkCmdBindDescriptorSets; D3D12 also creates SRV + sampler once.
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[4]{};
        for (uint32_t i = 0; i < 3; ++i) {
            bindings[i].binding = i;
            bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // only the pixel shader samples the G-buffer
        }
        bindings[3].binding = 3;
        bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[3].descriptorCount = 1;
        bindings[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 4;
        layoutInfo.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

        VkDescriptorPoolSize poolSizes[2]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        poolSizes[0].descriptorCount = 3; // albedo, normal, depth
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

        // The three sampled views the lighting pass reads (D3D12: t0 albedo, t1 normal, t2 depth SRV).
        const VkImageView sampledViews[3] = {
            m_colorSampledViews[0], // t0 gAlbedo
            m_colorSampledViews[1], // t1 gNormal
            m_depthSampledView,     // t2 gDepth
        };
        VkDescriptorImageInfo imageInfos[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            imageInfos[i].sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
            imageInfos[i].imageView = sampledViews[i];
            imageInfos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // matches the barriers around pass 2
        }

        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // imageView / imageLayout ignored for SAMPLER

        VkWriteDescriptorSet writes[4]{};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = m_descriptorSet;
            writes[i].dstBinding = i;
            writes[i].dstArrayElement = 0;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            writes[i].pImageInfo = &imageInfos[i];
        }
        writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[3].dstSet = m_descriptorSet;
        writes[3].dstBinding = 3;
        writes[3].dstArrayElement = 0;
        writes[3].descriptorCount = 1;
        writes[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[3].pImageInfo = &samplerInfo;
        vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
    }

    // =======================================================================
    // 6. Two pipelines, one per pass.
    //    G-buffer pipeline : against m_gbufferRenderPass; VertexPC input (binding 0, stride 24,
    //                        locations 0 = POSITION, 1 = COLOR); layout = push constants only
    //                        (128 bytes, VERTEX | FRAGMENT, b0 {mvp, world}); BACK culling + CCW
    //                        front + LESS depth test/write; TWO color-blend attachments (both
    //                        blending OFF, RGBA write) — one per MRT target.
    //    Lighting pipeline : against VkContext's own RenderPass() (swap chain format, CLEAR, final
    //                        PRESENT_SRC_KHR); EMPTY vertex input (SV_VertexID only); cull NONE;
    //                        depth test/write OFF; layout = descriptor set 0, NO push constants.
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
        // render_to_texture / instancing. It makes the G-buffer images match D3D12
        // top-left-origin orientation, and the lighting pass (same negative-height viewport)
        // therefore samples them in D3D12 order and writes the back buffer upright without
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

        // -------- G-buffer pipeline (cube -> albedo + normal MRTs + D32 depth) --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_gbuffer.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_gbuffer.ps.spv");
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
            // assigns in deferred_mrt_gbuffer.hlsl's VSInput declaration order.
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

            // MRT blend state: ONE VkPipelineColorBlendAttachmentState per color attachment
            // (attachmentCount = 2), both with blending OFF and RGBA write enabled.
            // D3D12 counterpart: BlendState.RenderTarget[0..1] with BlendEnable = FALSE.
            VkPipelineColorBlendAttachmentState blendAttachments[kGbufferTargetCount]{};
            for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
                blendAttachments[i].blendEnable = VK_FALSE;
                blendAttachments[i].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                blendAttachments[i].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
                blendAttachments[i].colorBlendOp = VK_BLEND_OP_ADD;
                blendAttachments[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blendAttachments[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                blendAttachments[i].alphaBlendOp = VK_BLEND_OP_ADD;
                blendAttachments[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            }
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = kGbufferTargetCount;
            blend.pAttachments = blendAttachments;

            // G-buffer pipeline layout = D3D12 G-buffer root signature: push constants only, NO
            // descriptor sets (mvp + world arrive through push constants), 128 bytes read by BOTH
            // the vertex shader (mvp) and the pixel shader (world for the face normal).
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(FrameData);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 0;
            layoutInfo.pSetLayouts = nullptr;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_gbufferPipelineLayout));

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
            info.layout = m_gbufferPipelineLayout;
            info.renderPass = m_gbufferRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_gbufferPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- lighting pipeline (fullscreen triangle: G-buffer + depth -> back buffer) --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_lighting.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_lighting.ps.spv");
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

            // No depth buffer in the lighting pass at all (VkContext's render pass has no depth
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

            // Lighting pipeline layout = D3D12 lighting root signature: descriptor set 0 (three
            // sampled images + sampler), NO push constants.
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_descriptorSetLayout;
            layoutInfo.pushConstantRangeCount = 0;
            layoutInfo.pPushConstantRanges = nullptr;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_lightingPipelineLayout));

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
            info.layout = m_lightingPipelineLayout;
            // VkContext's own render pass: color attachment = swap chain format, loadOp CLEAR,
            // initialLayout UNDEFINED, finalLayout PRESENT_SRC_KHR — the same pass every simple demo
            // draws into, reused here for the lighting pass (D3D12 uses the back-buffer RTV).
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_lightingPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("VkPipeline created (G-buffer pass -> 2 MRT attachments R8G8B8A8_UNORM + R16G16B16A16_SFLOAT + D32_SFLOAT depth, back-face culling; "
                 "lighting pass -> back buffer, 3 sampled images + POINT/CLAMP sampler, no depth)");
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
    // one mip level / array layer of the given aspect. Same helper as render_to_texture, with the
    // aspect passed in because the G-buffer depth image is transitioned through its DEPTH aspect.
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

    // G-buffer pass: render pass, two color images + depth image, two views each, one framebuffer.
    VkRenderPass m_gbufferRenderPass = VK_NULL_HANDLE;
    VkImage m_colorImages[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory m_colorMemories[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView m_colorAttachmentViews[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView m_colorSampledViews[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthAttachmentView = VK_NULL_HANDLE;
    VkImageView m_depthSampledView = VK_NULL_HANDLE;
    VkFramebuffer m_gbufferFramebuffer = VK_NULL_HANDLE;

    // Scene cube geometry.
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // Lighting pass: sampler + descriptor set 0 (albedo, normal, depth + sampler).
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    // Two pipelines, one per pass.
    VkPipelineLayout m_gbufferPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_gbufferPipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_lightingPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_lightingPipeline = VK_NULL_HANDLE;
};

} // namespace demo