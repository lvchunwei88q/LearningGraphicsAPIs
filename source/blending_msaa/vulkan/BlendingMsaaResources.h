// ---------------------------------------------------------------------------
// [Blending + MSAA] Vulkan resources — creation and one-time setup
//
// Twin of source/blending_msaa/d3d12/BlendingMsaaResources.h: same scene, same camera, same
// shader pair (shaders/blending_msaa.hlsl), same PSO fixed-function states, same numbers.
//
// Scene (fixed camera, same as depth_test: LookAt({2.6, 2.0, 3.4}) -> origin, FOV 0.9):
//   * OPAQUE      : the depth_test cube, scaled to 0.9 and rotating around Y + X, alpha = 1.0,
//                   back-face culling, depth test LESS + depth write ON, blending OFF.
//   * TRANSPARENT : 5 semi-transparent quads (RGBA, alpha 0.45) placed perpendicular to the view
//                   direction ("billboards") at increasing view depths, stored and drawn far -> near:
//                     Q0 depth 5.2 (behind the cube, occluded by the cube's depth),
//                     Q1 3.0, Q2 2.6, Q3 2.2, Q4 1.8 (in front of the cube, over its corners).
//                   Transparent pipeline: blending SRC_ALPHA / INV_SRC_ALPHA + ADD (color AND alpha),
//                   depth test LESS, depth WRITE OFF, culling OFF.
//
// MSAA on Vulkan: multisample image + single-sampled destination
// ----------------------------------------------------------------------
// A swap chain image is always single-sampled. The 4x MSAA color + depth targets are therefore
// plain device-local VkImages with samples = VK_SAMPLE_COUNT_4_BIT, rendered by the demo's own
// render pass (color attachment 0 = 4x RGBA8, depth attachment 1 = 4x D32_SFLOAT), just like
// D3D12 renders into a separate SampleDesc{4,0} texture. The 4 samples must then become one
// sample per pixel ("resolve").
//
// Chosen path: vkCmdResolveImage into an intermediate single-sampled image, then a fullscreen
// POINT pass onto the swap chain.
//   Why not the two alternatives:
//   1) resolve INSIDE the render pass (pResolveAttachments -> swap chain image view). That is the
//      cleanest Vulkan way (one pass, implicit resolve at vkCmdEndRenderPass, swap chain image in
//      COLOR_ATTACHMENT layout), but it needs the swap chain's VkImageView, which vk::Context keeps
//      private (it only exposes Framebuffer(imageIndex) and RenderPass()).
//   2) vkCmdResolveImage straight into the swap chain image. That needs the swap chain image created
//      with VK_IMAGE_USAGE_TRANSFER_DST_BIT plus access to the VkImage handle; vk::Context creates
//      the swap chain with COLOR_ATTACHMENT | TRANSFER_SRC only (TRANSFER_SRC is for --screenshot).
//      Changing vk::Context's imageUsage is a shared-foundation change and is not done here.
//   So the resolve goes to a single-sampled RGBA8 "resolved" image (TRANSFER_DST | SAMPLED), and a
//   fullscreen triangle samples it 1:1 with a POINT sampler into the swap chain. The present pass
//   reuses render_to_texture_present.{vs,ps}.spv (SV_VertexID triangle, sampler at set 0 binding 1)
//   exactly like compute_shader and render_to_texture do. D3D12 needs none of this because its
//   ResolveSubresource may write the back buffer directly (RESOLVE_DEST state).
//
// Vulkan barriers per frame (D3D12 twin in parentheses):
//   MSAA color   COLOR_ATTACHMENT_OPTIMAL (render pass clear + draws)
//                --BARRIER 1--> TRANSFER_SRC_OPTIMAL          (D3D12: RENDER_TARGET  -> RESOLVE_SOURCE)
//                vkCmdResolveImage writes the resolved image
//                --BARRIER 3--> COLOR_ATTACHMENT_OPTIMAL      (D3D12: RESOLVE_SOURCE -> RENDER_TARGET)
//   resolved     TRANSFER_DST_OPTIMAL (set once at Init / by BARRIER 4 of the previous frame)
//                --(resolve writes)--
//                --BARRIER 2--> SHADER_READ_ONLY_OPTIMAL      (present pass samples it)
//                present pass (fullscreen triangle -> swap chain image, layout handled by vk::Context)
//                --BARRIER 4--> TRANSFER_DST_OPTIMAL          (ready for next frame's resolve)
//   MSAA depth   stays inside the render pass (loadOp CLEAR, storeOp DONT_CARE, initialLayout
//                UNDEFINED, finalLayout DEPTH_STENCIL_ATTACHMENT_OPTIMAL) -> no per-frame barrier,
//                same as D3D12's DEPTH_WRITE-only depth target.
//   swap chain   no manual barrier: vk::Context's render pass transitions the acquired image from
//                UNDEFINED to COLOR_ATTACHMENT_OPTIMAL on entry and to PRESENT_SRC_KHR on exit, and
//                vk::Context::EndFrame records the --screenshot copy (TRANSFER_SRC) after the pass.
//
// Resize: vk::Context currently has no swap chain rebuild path (a fixed-size window; on
// OUT_OF_DATE BeginFrame returns frame.cmd == NULL and the frame is skipped), so the MSAA color,
// depth and resolved images are created once at Init from m_context->Extent() and are not rebuilt
// on resize — the same limitation as the D3D12 twin and every other Vulkan demo in this repo.
// Rebuilding them together with the swap chain is the subject of the resize_swapchain_rebuild demo.
//
// D3D12 <-> Vulkan mapping for this demo:
//   MSAA color texture SampleDesc{4,0}, RTV TEXTURE2DMS        <-> VkImage samples=4, COLOR_ATTACHMENT_BIT | TRANSFER_SRC_BIT, view = color attachment
//   MSAA depth texture SampleDesc{4,0}, DSV TEXTURE2DMS        <-> VkImage samples=4, DEPTH_STENCIL_ATTACHMENT_BIT, D32_SFLOAT
//   MSAA color/depth cleared by Clear*View                     <-> attachment loadOp = CLEAR in the render pass (+ VkClearValue)
//   PSO SampleDesc {4,0} + MultisampleEnable                   <-> VkPipelineMultisampleStateCreateInfo rasterizationSamples = 4
//   BlendState SRC_ALPHA / INV_SRC_ALPHA, ADD, write RGBA      <-> VkPipelineColorBlendAttachmentState (same factors, mask RGBA)
//   DepthStencilState opaque: write ALL / LESS                 <-> opaque pipeline: depthWriteEnable = TRUE, compare LESS
//   DepthStencilState transparent: write ZERO / LESS           <-> transparent pipeline: depthWriteEnable = FALSE, compare LESS
//   PSO SampleDesc {1,0} for the back buffer (no such PSO)     <-> present pipeline rasterizationSamples = 1
//   Root signature: b0 16 DWORDs                               <-> pipeline layout: 0 sets + VkPushConstantRange{VERTEX,0,64}
//   ResolveSubresource(backBuffer, msaaColor, RGBA8_UNORM)     <-> vkCmdResolveImage(msaaColor -> resolved RGBA8) + fullscreen POINT present
//   AlphaToCoverageEnable = FALSE                               <-> alphaToCoverageEnable = VK_FALSE, alphaToOneEnable = VK_FALSE
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include "VkContext.h"

#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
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

// --- Camera shared by the vertex setup here and the per-frame matrices in BlendingMsaaDemo.h ---
// Same values as the D3D12 twin; the cube is just scaled down (0.9) in its vertices.
inline common::float3 CameraEye() { return {2.6f, 2.0f, 3.4f}; }
inline common::float3 CameraTarget() { return {0.0f, 0.0f, 0.0f}; }
inline common::float3 CameraUp() { return {0.0f, 1.0f, 0.0f}; }
inline common::float4x4 CameraView() {
    return common::LookAt(CameraEye(), CameraTarget(), CameraUp());
}
inline common::float4x4 CameraProjection(float aspect) {
    return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
}

// Matches TransformData in shaders/blending_msaa.hlsl (b0: float4x4 mvp = 64 bytes). Pushed as a
// push constant instead of D3D12's root constants; the 64 bytes are a bit-for-bit copy of the
// common::float4x4 the demo computes.
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "push constant block must match shader b0 (float4x4 mvp = 64 bytes)");

class BlendingMsaaResources {
public:
    // 4x MSAA, matching both MSAA pipelines' rasterizationSamples and the RTV/DSV sample count.
    static constexpr uint32_t kSampleCount = 4;
    static constexpr VkSampleCountFlagBits kSampleCountFlag = VK_SAMPLE_COUNT_4_BIT; // D3D12: SampleDesc{4,0}
    // MSAA color format == resolved format == R8G8B8A8_UNORM (same as D3D12 kMsaaColorFormat); the
    // present pipeline samples it as RGBA8 and writes the B8G8R8A8_UNORM swap chain.
    static constexpr VkFormat kMsaaColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kCubeIndexCount = 36;  // 6 faces * 2 triangles * 3 indices
    static constexpr uint32_t kQuadVertexCount = 30; // 5 quads * 6 vertices (no index buffer)

    void Init(vk::Context& context) {
        m_context = &context;
        CreateSampleTargets();
        CreateOffscreenRenderPass();
        CreateOffscreenFramebuffer();
        CreateGeometryBuffers();
        CreateSamplerAndDescriptor();
        CreatePipelines();
    }

    // Called by DemoRunner after WaitIdle(); destroys everything in reverse creation order.
    void Shutdown() {
        VkDevice device = m_context->Device();

        vkDestroyPipeline(device, m_presentPipeline, nullptr);
        vkDestroyPipeline(device, m_transparentPipeline, nullptr);
        vkDestroyPipeline(device, m_opaquePipeline, nullptr);
        vkDestroyPipelineLayout(device, m_presentPipelineLayout, nullptr);
        vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);

        vkDestroyDescriptorPool(device, m_presentDescriptorPool, nullptr);
        vkDestroyDescriptorSetLayout(device, m_presentSetLayout, nullptr);
        vkDestroySampler(device, m_sampler, nullptr);

        vkDestroyBuffer(device, m_quadVertexBuffer, nullptr);
        vkFreeMemory(device, m_quadVertexMemory, nullptr);
        vkDestroyBuffer(device, m_indexBuffer, nullptr);
        vkFreeMemory(device, m_indexMemory, nullptr);
        vkDestroyBuffer(device, m_cubeVertexBuffer, nullptr);
        vkFreeMemory(device, m_cubeVertexMemory, nullptr);

        vkDestroyFramebuffer(device, m_offscreenFramebuffer, nullptr);
        vkDestroyImageView(device, m_resolvedSampledView, nullptr);
        vkDestroyImageView(device, m_msaaDepthView, nullptr);
        vkDestroyImageView(device, m_msaaColorView, nullptr);
        vkDestroyImage(device, m_resolvedImage, nullptr);
        vkFreeMemory(device, m_resolvedMemory, nullptr);
        vkDestroyImage(device, m_msaaDepthImage, nullptr);
        vkFreeMemory(device, m_msaaDepthMemory, nullptr);
        vkDestroyImage(device, m_msaaColorImage, nullptr);
        vkFreeMemory(device, m_msaaColorMemory, nullptr);
        vkDestroyRenderPass(device, m_renderPass, nullptr);

        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_presentVsBytecode.clear();
        m_presentPsBytecode.clear();
        m_context = nullptr;
    }

    // ---- Accessors used by BlendingMsaaDemo.h ----
    VkRenderPass RenderPass() const { return m_renderPass; }
    VkFramebuffer OffscreenFramebuffer() const { return m_offscreenFramebuffer; }

    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }
    VkPipeline OpaquePipeline() const { return m_opaquePipeline; }
    VkPipeline TransparentPipeline() const { return m_transparentPipeline; }

    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_presentDescriptorSet; }

    VkBuffer CubeVertexBuffer() const { return m_cubeVertexBuffer; }
    VkBuffer CubeIndexBuffer() const { return m_indexBuffer; }
    VkBuffer QuadVertexBuffer() const { return m_quadVertexBuffer; }

    VkImage MsaaColorImage() const { return m_msaaColorImage; }
    VkImage ResolvedImage() const { return m_resolvedImage; }

    // BARRIER 1 / BARRIER 3: transitions the 4x MSAA color image between the render-pass attachment
    // layout and the resolve-source layout.
    void RecordMsaaColorBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                                VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_msaaColorImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

    // BARRIER 2 / BARRIER 4: transitions the single-sampled resolved image between the resolve
    // destination layout and the sampled-image layout the present pass reads it in.
    void RecordResolvedBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                               VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                               VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_resolvedImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

private:
    // =======================================================================
    // Geometry — identical constants to source/blending_msaa/d3d12/BlendingMsaaResources.h.
    // =======================================================================
    // Opaque cube: the exact depth_test cube (same corners, same colors, same 36 CCW indices),
    // only scaled to half-extent 0.9 so the transparent quads around it stay inside the view.
    static constexpr common::VertexPCA kCubeVertices[8] = {
        {{-0.9f, -0.9f, -0.9f}, {0.25f, 0.25f, 0.25f, 1.0f}}, // 0: back-bottom-left
        {{ 0.9f, -0.9f, -0.9f}, {1.00f, 0.25f, 0.25f, 1.0f}}, // 1: back-bottom-right
        {{ 0.9f,  0.9f, -0.9f}, {1.00f, 1.00f, 0.25f, 1.0f}}, // 2: back-top-right
        {{-0.9f,  0.9f, -0.9f}, {0.25f, 1.00f, 0.25f, 1.0f}}, // 3: back-top-left
        {{-0.9f, -0.9f,  0.9f}, {0.25f, 0.25f, 1.00f, 1.0f}}, // 4: front-bottom-left
        {{ 0.9f, -0.9f,  0.9f}, {1.00f, 0.25f, 1.00f, 1.0f}}, // 5: front-bottom-right
        {{ 0.9f,  0.9f,  0.9f}, {1.00f, 1.00f, 1.00f, 1.0f}}, // 6: front-top-right
        {{-0.9f,  0.9f,  0.9f}, {0.25f, 1.00f, 1.00f, 1.0f}}, // 7: front-top-left
    };

    // Same 36 uint16 indices as depth_test: CCW when seen from outside; frontFace COUNTER_CLOCKWISE.
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // One transparent quad, described in VIEW space (see the D3D12 twin for the full explanation).
    struct QuadSpec {
        float depth;
        float offsetX;
        float offsetY;
        float halfW;
        float halfH;
        float rotation;
        float color[4];
    };

    // Fixed order FAR -> NEAR; must match the D3D12 twin value for value.
    static constexpr QuadSpec kQuads[5] = {
        {5.2f,  0.000f,  0.000f, 1.400f, 0.980f,  0.15f, {0.65f, 0.30f, 0.95f, 0.45f}}, // Q0 violet, behind cube
        {3.0f,  0.564f,  0.242f, 0.423f, 0.274f,  0.25f, {1.00f, 0.28f, 0.22f, 0.45f}}, // Q1 red,    cube upper-right
        {2.6f,  0.000f,  0.192f, 0.366f, 0.237f, -0.35f, {0.22f, 0.95f, 0.35f, 0.45f}}, // Q2 green,  cube top-center
        {2.2f,  0.310f, -0.177f, 0.325f, 0.207f,  0.40f, {0.28f, 0.46f, 1.00f, 0.45f}}, // Q3 blue,   cube lower-right
        {1.8f, -0.230f, -0.145f, 0.271f, 0.174f, -0.18f, {1.00f, 0.82f, 0.26f, 0.45f}}, // Q4 amber,  cube lower-left
    };

    // Builds the 5 quads (2 triangles = 6 vertices each) in WORLD space, perpendicular to the
    // camera's forward axis; identical math to the D3D12 twin so both backends upload bit-identical
    // VertexPCA data.
    static std::array<common::VertexPCA, kQuadVertexCount> BuildQuadVertices() {
        const common::float3 eye = CameraEye();
        const common::float3 forward = common::Normalize(CameraTarget() - eye);
        const common::float3 right = common::Normalize(common::Cross(forward, CameraUp()));
        const common::float3 up = common::Cross(right, forward);

        static constexpr float kCornerLocal[6][2] = {
            {-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f},
            {-1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f},
        };

        std::array<common::VertexPCA, kQuadVertexCount> vertices{};
        for (int q = 0; q < 5; ++q) {
            const QuadSpec& spec = kQuads[q];
            const common::float3 center = eye + forward * spec.depth +
                                          right * spec.offsetX + up * spec.offsetY;
            const float c = std::cos(spec.rotation);
            const float s = std::sin(spec.rotation);
            for (int v = 0; v < 6; ++v) {
                const float dx = kCornerLocal[v][0] * spec.halfW;
                const float dy = kCornerLocal[v][1] * spec.halfH;
                const float rx = c * dx - s * dy;
                const float ry = s * dx + c * dy;
                const common::float3 world = center + right * rx + up * ry;
                common::VertexPCA& out = vertices[static_cast<std::size_t>(q * 6 + v)];
                out.position[0] = world.x;
                out.position[1] = world.y;
                out.position[2] = world.z;
                out.color[0] = spec.color[0];
                out.color[1] = spec.color[1];
                out.color[2] = spec.color[2];
                out.color[3] = spec.color[3];
            }
        }
        return vertices;
    }

    // =======================================================================
    // 1. 4x MSAA color + depth targets, single-sampled resolved image, and the one-time layout
    //    transitions (D3D12 creates the resources directly in RENDER_TARGET / DEPTH_WRITE state and
    //    resolves into the back buffer; Vulkan images always start in UNDEFINED).
    // =======================================================================
    void CreateSampleTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- 4x MSAA color image: R8G8B8A8_UNORM, samples = 4, COLOR_ATTACHMENT | TRANSFER_SRC ---
        // It is written inside the render pass (COLOR_ATTACHMENT_BIT) and read by vkCmdResolveImage as
        // the resolve source (TRANSFER_SRC_BIT + VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL). Forgetting
        // TRANSFER_SRC_BIT makes validation flag both the barrier into TRANSFER_SRC_OPTIMAL
        // (VUID-VkImageMemoryBarrier-oldLayout-01212) and vkCmdResolveImage itself
        // (VUID-vkCmdResolveImage-srcImage-06762). It is never sampled: the single-sampled resolved
        // image is what the present pass samples (SAMPLED_BIT lives there).
        VkImageCreateInfo colorInfo{};
        colorInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        colorInfo.imageType = VK_IMAGE_TYPE_2D;
        colorInfo.format = kMsaaColorFormat;
        colorInfo.extent = {extent.width, extent.height, 1};
        colorInfo.mipLevels = 1;
        colorInfo.arrayLayers = 1;
        colorInfo.samples = kSampleCountFlag; // D3D12: SampleDesc {4, 0}
        colorInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        colorInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        colorInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        colorInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &colorInfo, nullptr, &m_msaaColorImage));

        VkMemoryRequirements colorReq{};
        vkGetImageMemoryRequirements(device, m_msaaColorImage, &colorReq);
        VkMemoryAllocateInfo colorAlloc{};
        colorAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        colorAlloc.allocationSize = colorReq.size;
        colorAlloc.memoryTypeIndex = FindMemoryType(physical, colorReq.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &colorAlloc, nullptr, &m_msaaColorMemory));
        VK_CHECK(vkBindImageMemory(device, m_msaaColorImage, m_msaaColorMemory, 0));

        VkImageViewCreateInfo colorViewInfo{};
        colorViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        colorViewInfo.image = m_msaaColorImage;
        colorViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        colorViewInfo.format = kMsaaColorFormat;
        colorViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        colorViewInfo.subresourceRange.levelCount = 1;
        colorViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &colorViewInfo, nullptr, &m_msaaColorView));

        // --- 4x MSAA depth image: D32_SFLOAT, samples = 4 ---
        // The sample count of the depth attachment must equal the color attachment's (both 4x), and
        // it is never used outside the render pass -> loadOp CLEAR, storeOp DONT_CARE, no per-frame
        // barrier (D3D12: DEPTH_WRITE for its whole life).
        VkImageCreateInfo depthInfo{};
        depthInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthInfo.imageType = VK_IMAGE_TYPE_2D;
        depthInfo.format = kDepthFormat;
        depthInfo.extent = {extent.width, extent.height, 1};
        depthInfo.mipLevels = 1;
        depthInfo.arrayLayers = 1;
        depthInfo.samples = kSampleCountFlag;
        depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depthInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depthInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &depthInfo, nullptr, &m_msaaDepthImage));

        VkMemoryRequirements depthReq{};
        vkGetImageMemoryRequirements(device, m_msaaDepthImage, &depthReq);
        VkMemoryAllocateInfo depthAlloc{};
        depthAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAlloc.allocationSize = depthReq.size;
        depthAlloc.memoryTypeIndex = FindMemoryType(physical, depthReq.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &depthAlloc, nullptr, &m_msaaDepthMemory));
        VK_CHECK(vkBindImageMemory(device, m_msaaDepthImage, m_msaaDepthMemory, 0));

        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = m_msaaDepthImage;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = kDepthFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &depthViewInfo, nullptr, &m_msaaDepthView));

        // --- single-sampled RESOLVED image: R8G8B8A8_UNORM, TRANSFER_DST | SAMPLED ---
        // vkCmdResolveImage writes it (destination), the present pipeline samples it (POINT, 1:1).
        VkImageCreateInfo resolvedInfo{};
        resolvedInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        resolvedInfo.imageType = VK_IMAGE_TYPE_2D;
        resolvedInfo.format = kMsaaColorFormat;
        resolvedInfo.extent = {extent.width, extent.height, 1};
        resolvedInfo.mipLevels = 1;
        resolvedInfo.arrayLayers = 1;
        resolvedInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        resolvedInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        resolvedInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        resolvedInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        resolvedInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &resolvedInfo, nullptr, &m_resolvedImage));

        VkMemoryRequirements resolvedReq{};
        vkGetImageMemoryRequirements(device, m_resolvedImage, &resolvedReq);
        VkMemoryAllocateInfo resolvedAlloc{};
        resolvedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        resolvedAlloc.allocationSize = resolvedReq.size;
        resolvedAlloc.memoryTypeIndex = FindMemoryType(physical, resolvedReq.memoryTypeBits,
                                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &resolvedAlloc, nullptr, &m_resolvedMemory));
        VK_CHECK(vkBindImageMemory(device, m_resolvedImage, m_resolvedMemory, 0));

        VkImageViewCreateInfo resolvedViewInfo{};
        resolvedViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        resolvedViewInfo.image = m_resolvedImage;
        resolvedViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        resolvedViewInfo.format = kMsaaColorFormat;
        resolvedViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        resolvedViewInfo.subresourceRange.levelCount = 1;
        resolvedViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &resolvedViewInfo, nullptr, &m_resolvedSampledView));

        // --- one-shot transitions: UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL (MSAA color) and
        //     UNDEFINED -> TRANSFER_DST_OPTIMAL (resolved image) ---
        // D3D12 creates m_msaaColor directly in D3D12_RESOURCE_STATE_RENDER_TARGET; Vulkan images
        // always start in UNDEFINED, so the layout the render pass declares as initialLayout has to be
        // reached once with an explicit barrier. The resolved image is set to its "resolve destination"
        // layout once here; every later cycle closes through BARRIER 2 and BARRIER 4 in the demo.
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

        RecordImageBarrier(initCmd, m_msaaColorImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        RecordImageBarrier(initCmd, m_resolvedImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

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

        LOG_INFO("[MSAA] %ux%u targets: color RGBA8_UNORM %ux (VkImage COLOR_ATTACHMENT|TRANSFER_SRC) + depth D32_FLOAT %ux (DEPTH_STENCIL_ATTACHMENT), initial -> COLOR_ATTACHMENT_OPTIMAL; single-sampled resolved RGBA8 (TRANSFER_DST|SAMPLED) initial -> TRANSFER_DST_OPTIMAL; resolve via vkCmdResolveImage + fullscreen POINT present (swap chain stays single-sampled COLOR_ATTACHMENT)",
                 extent.width, extent.height, kSampleCount, kSampleCount);
    }

    // =======================================================================
    // 2. Offscreen render pass: 2 attachments, 1 subpass
    //      attachment 0: 4x MSAA color  (loadOp CLEAR, storeOp STORE, COLOR_ATTACHMENT_OPTIMAL in/out)
    //      attachment 1: 4x depth        (loadOp CLEAR, storeOp DONT_CARE, UNDEFINED -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
    //    D3D12 has no render pass object: OMSetRenderTargets + ClearRenderTargetView/ClearDepthStencilView
    //    + the PSO's RTVFormats/DSVFormat/SampleDesc describe the same thing.
    // =======================================================================
    void CreateOffscreenRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = kMsaaColorFormat;
        color.samples = kSampleCountFlag;                 // 4x MSAA color attachment
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;       // ClearRenderTargetView(kClearColor)
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;     // keep it for vkCmdResolveImage after the pass
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = kSampleCountFlag;                 // must equal the color attachment's sample count
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;       // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; // depth is never read after the pass
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // contents discarded by the clear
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

        // Same two-dependency pair as render_to_texture / depth_test vulkan: the pass waits for
        // color + early-depth writes; after the pass every color/depth write is visible to the
        // resolve (TRANSFER) and to the next frame's COLOR_ATTACHMENT_OUTPUT writes, which the
        // manual barriers in BlendingMsaaDemo.h then transition.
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
        dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT |
                                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT |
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
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_renderPass));
    }

    // =======================================================================
    // 3. One offscreen framebuffer (MSAA color view + MSAA depth view). Unlike the present pass,
    //    there is a single framebuffer (not one per swap chain image) because the targets are not
    //    swap chain images. D3D12: OM render targets are bound per draw via OMSetRenderTargets.
    // =======================================================================
    void CreateOffscreenFramebuffer() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();
        const VkImageView attachments[2] = {m_msaaColorView, m_msaaDepthView};

        VkFramebufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        info.renderPass = m_renderPass;
        info.attachmentCount = 2;
        info.pAttachments = attachments;
        info.width = extent.width;
        info.height = extent.height;
        info.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &info, nullptr, &m_offscreenFramebuffer));
    }

    // =======================================================================
    // 4. Geometry buffers (host-visible + coherent, CPU writes once, GPU reads directly):
    //    cube vertices 8 x VertexPCA (224 B), cube indices 36 x uint16 (72 B),
    //    quad vertices 30 x VertexPCA (840 B, world space, far -> near).
    // =======================================================================
    void CreateGeometryBuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        void* cubeMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_cubeVertexBuffer, m_cubeVertexMemory, &cubeMapped);
        std::memcpy(cubeMapped, kCubeVertices, sizeof(kCubeVertices));
        vkUnmapMemory(device, m_cubeVertexMemory);

        void* indexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeIndices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         m_indexBuffer, m_indexMemory, &indexMapped);
        std::memcpy(indexMapped, kCubeIndices, sizeof(kCubeIndices));
        vkUnmapMemory(device, m_indexMemory);

        const std::array<common::VertexPCA, kQuadVertexCount> quadVertices = BuildQuadVertices();
        void* quadMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(quadVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_quadVertexBuffer, m_quadVertexMemory, &quadMapped);
        std::memcpy(quadMapped, quadVertices.data(), sizeof(quadVertices));
        vkUnmapMemory(device, m_quadVertexMemory);

        LOG_INFO("[Blending] geometry: opaque cube 8 vertices + %u indices (half-extent 0.9, alpha 1.0); transparent %u world-space quad vertices (5 quads, alpha 0.45, fixed far->near order: depths 5.2, 3.0, 2.6, 2.2, 1.8)",
                 kCubeIndexCount, kQuadVertexCount);
    }

    // =======================================================================
    // 5. Present sampler (POINT + CLAMP) and its descriptor set (set 0: binding 0 SAMPLED_IMAGE =
    //    resolved image, binding 1 SAMPLER), same as render_to_texture / compute_shader's present
    //    resources. The MSAA pipelines use NO descriptors at all (only push constants), so the
    //    demo has just this one descriptor set.
    // =======================================================================
    void CreateSamplerAndDescriptor() {
        VkDevice device = m_context->Device();

        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.magFilter = VK_FILTER_NEAREST;
        samplerInfo.minFilter = VK_FILTER_NEAREST;
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.mipLodBias = 0.0f;
        samplerInfo.anisotropyEnable = VK_FALSE;
        samplerInfo.maxAnisotropy = 1.0f;
        samplerInfo.compareEnable = VK_FALSE;
        samplerInfo.compareOp = VK_COMPARE_OP_NEVER;
        samplerInfo.minLod = 0.0f;
        samplerInfo.maxLod = FLT_MAX;
        samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        samplerInfo.unnormalizedCoordinates = VK_FALSE;
        VK_CHECK(vkCreateSampler(device, &samplerInfo, nullptr, &m_sampler));

        // Descriptor set layout: set 0, binding 0 SAMPLED_IMAGE (t0 in the HLSL), binding 1 SAMPLER (s0).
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
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_presentSetLayout));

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
        VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_presentDescriptorPool));

        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.descriptorPool = m_presentDescriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &m_presentSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &allocInfo, &m_presentDescriptorSet));

        VkDescriptorImageInfo imageInfos[2]{};
        imageInfos[0].sampler = VK_NULL_HANDLE;
        imageInfos[0].imageView = m_resolvedSampledView;
        imageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageInfos[1].sampler = m_sampler;
        imageInfos[1].imageView = VK_NULL_HANDLE;
        imageInfos[1].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = m_presentDescriptorSet;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[0].pImageInfo = &imageInfos[0];
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = m_presentDescriptorSet;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[1].pImageInfo = &imageInfos[1];
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
    }

    // =======================================================================
    // 6. Pipelines: TWO MSAA graphics pipelines from ONE shader pair + a present pipeline.
    //
    //    OPAQUE pipeline (D3D12 PSO: BlendEnable FALSE, DepthWriteMask ALL, CullMode BACK)
    //      blending OFF, depth test LESS + depth write ON, cullMode BACK, frontFace COUNTER_CLOCKWISE
    //    TRANSPARENT pipeline (D3D12 PSO: BlendEnable TRUE SRC_ALPHA/INV_SRC_ALPHA + ADD, depth write ZERO, CullMode NONE)
    //      blending ON (color AND alpha), depth test LESS + depth write OFF, cullMode NONE
    //    Both: rasterizationSamples = 4, alphaToCoverageEnable = FALSE, alphaToOneEnable = FALSE,
    //          VertexPCA input (POSITION float3 + COLOR float4), renderPass = the 4x MSAA render pass.
    //
    //    Pipeline layout for both: ZERO descriptor sets, ONE VkPushConstantRange { VERTEX, 0, 64 }.
    //    (D3D12: root signature with a single b0 32-bit-constants parameter, VERTEX visibility.)
    //
    //    PRESENT pipeline (reuses render_to_texture_present.{vs,ps}.spv): no vertex input, cull NONE,
    //    depth test/write off, blend off, rasterizationSamples = 1, layout = present set 0 SAMPLED_IMAGE
    //    + SAMPLER, renderPass = vk::Context's swap-chain render pass.
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.vs.spv");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.ps.spv");
        VkShaderModule vsModule = MakeShaderModule(device, m_vsBytecode);
        VkShaderModule psModule = MakeShaderModule(device, m_psBytecode);

        // ---- MSAA pipeline layout: 0 descriptor sets + 1 push constant range (64 B, VERTEX) ----
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT; // only the VS reads mvp, same as D3D12 visibility VERTEX
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 0;
        layoutInfo.pSetLayouts = nullptr;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // ---- Vertex input: binding 0, VertexPCA stride 28, attributes from common/Vertex.h ----
        const VkVertexInputBindingDescription binding = common::VertexBindingDescription(sizeof(common::VertexPCA));
        const std::array<VkVertexInputAttributeDescription, 2> attributes = common::VertexPCAAttributes();
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
        vertexInput.pVertexAttributeDescriptions = attributes.data();

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // Negative-height viewport: Vulkan's framebuffer origin is top-left like D3D12, but clip-space
        // Y is flipped; the negative height maps clip-space +Y to screen down, so the cube and quads
        // appear in the same orientation as the D3D12 twin (same convention as every Vulkan demo here).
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
        multisample.rasterizationSamples = kSampleCountFlag; // 4x MSAA (D3D12: SampleDesc{4,0} + MultisampleEnable)
        multisample.sampleShadingEnable = VK_FALSE;          // PS runs once per pixel, not per sample
        multisample.alphaToCoverageEnable = VK_FALSE;        // D3D12: BlendState.AlphaToCoverageEnable = FALSE
        multisample.alphaToOneEnable = VK_FALSE;

        const VkColorComponentFlags kWriteRgba = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

        VkPipelineColorBlendAttachmentState blendOpaque{};
        blendOpaque.blendEnable = VK_FALSE; // writes the cube color unchanged
        blendOpaque.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blendOpaque.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        blendOpaque.colorBlendOp = VK_BLEND_OP_ADD;
        blendOpaque.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blendOpaque.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        blendOpaque.alphaBlendOp = VK_BLEND_OP_ADD;
        blendOpaque.colorWriteMask = kWriteRgba;

        VkPipelineColorBlendAttachmentState blendTransparent = blendOpaque;
        blendTransparent.blendEnable = VK_TRUE; // alpha blending ON (D3D12: BlendEnable = TRUE)
        blendTransparent.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blendTransparent.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blendTransparent.colorBlendOp = VK_BLEND_OP_ADD;
        // Alpha channel follows the same equation (matches D3D12 SrcBlendAlpha/DestBlendAlpha).
        blendTransparent.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blendTransparent.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blendTransparent.alphaBlendOp = VK_BLEND_OP_ADD;
        blendTransparent.colorWriteMask = kWriteRgba;

        // Shared graphics state for both MSAA pipelines; only blend / depth-write / cull differ.
        auto createMsaaPipeline = [&](const VkPipelineColorBlendAttachmentState& blend, VkCullModeFlags cullMode,
                                      VkBool32 depthWriteEnable) {
            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = cullMode; // BACK for opaque, NONE for transparent (D3D12 CullMode BACK / NONE)
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; // D3D12: FrontCounterClockwise = TRUE
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_TRUE;             // both passes test depth LESS
            depthStencil.depthWriteEnable = depthWriteEnable;   // opaque ON (ALL), transparent OFF (ZERO)
            depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;   // D3D12: D3D12_COMPARISON_FUNC_LESS
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            VkPipelineColorBlendStateCreateInfo colorBlend{};
            colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            colorBlend.logicOpEnable = VK_FALSE;
            colorBlend.attachmentCount = 1;
            colorBlend.pAttachments = &blend;

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vsModule;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = psModule;
            stages[1].pName = "main";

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
            info.pColorBlendState = &colorBlend;
            info.layout = m_pipelineLayout;
            info.renderPass = m_renderPass; // the 4x MSAA offscreen render pass
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;

            VkPipeline pipeline = VK_NULL_HANDLE;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));
            return pipeline;
        };

        m_opaquePipeline = createMsaaPipeline(blendOpaque, VK_CULL_MODE_BACK_BIT, VK_TRUE);
        m_transparentPipeline = createMsaaPipeline(blendTransparent, VK_CULL_MODE_NONE, VK_FALSE);

        vkDestroyShaderModule(device, psModule, nullptr);
        vkDestroyShaderModule(device, vsModule, nullptr);

        // ---- Present pipeline layout: 1 set = m_presentSetLayout, no push constants ----
        VkPipelineLayoutCreateInfo presentLayoutInfo{};
        presentLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        presentLayoutInfo.setLayoutCount = 1;
        presentLayoutInfo.pSetLayouts = &m_presentSetLayout;
        presentLayoutInfo.pushConstantRangeCount = 0;
        VK_CHECK(vkCreatePipelineLayout(device, &presentLayoutInfo, nullptr, &m_presentPipelineLayout));

        // ---- Present pipeline: reused render_to_texture_present.{vs,ps}.spv, fullscreen triangle ----
        m_presentVsBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.spv");
        m_presentPsBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.spv");
        VkShaderModule presentVs = MakeShaderModule(device, m_presentVsBytecode);
        VkShaderModule presentPs = MakeShaderModule(device, m_presentPsBytecode);

        VkPipelineVertexInputStateCreateInfo presentVertexInput{};
        presentVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        presentVertexInput.vertexBindingDescriptionCount = 0;
        presentVertexInput.vertexAttributeDescriptionCount = 0;

        VkPipelineInputAssemblyStateCreateInfo presentInputAssembly{};
        presentInputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        presentInputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineRasterizationStateCreateInfo presentRaster{};
        presentRaster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        presentRaster.depthClampEnable = VK_FALSE;
        presentRaster.rasterizerDiscardEnable = VK_FALSE;
        presentRaster.polygonMode = VK_POLYGON_MODE_FILL;
        presentRaster.cullMode = VK_CULL_MODE_NONE;
        presentRaster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        presentRaster.depthBiasEnable = VK_FALSE;
        presentRaster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo presentMultisample{};
        presentMultisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        presentMultisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT; // the swap chain is single-sampled
        presentMultisample.sampleShadingEnable = VK_FALSE;
        presentMultisample.alphaToCoverageEnable = VK_FALSE;
        presentMultisample.alphaToOneEnable = VK_FALSE;

        VkPipelineDepthStencilStateCreateInfo presentDepthStencil{};
        presentDepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        presentDepthStencil.depthTestEnable = VK_FALSE;
        presentDepthStencil.depthWriteEnable = VK_FALSE;
        presentDepthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        presentDepthStencil.depthBoundsTestEnable = VK_FALSE;
        presentDepthStencil.stencilTestEnable = VK_FALSE;

        VkPipelineColorBlendAttachmentState presentBlend{};
        presentBlend.blendEnable = VK_FALSE;
        presentBlend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        presentBlend.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        presentBlend.colorBlendOp = VK_BLEND_OP_ADD;
        presentBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        presentBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        presentBlend.alphaBlendOp = VK_BLEND_OP_ADD;
        presentBlend.colorWriteMask = kWriteRgba;
        VkPipelineColorBlendStateCreateInfo presentColorBlend{};
        presentColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        presentColorBlend.logicOpEnable = VK_FALSE;
        presentColorBlend.attachmentCount = 1;
        presentColorBlend.pAttachments = &presentBlend;

        VkPipelineShaderStageCreateInfo presentStages[2]{};
        presentStages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        presentStages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        presentStages[0].module = presentVs;
        presentStages[0].pName = "main";
        presentStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        presentStages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        presentStages[1].module = presentPs;
        presentStages[1].pName = "main";

        VkGraphicsPipelineCreateInfo presentInfo{};
        presentInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        presentInfo.stageCount = 2;
        presentInfo.pStages = presentStages;
        presentInfo.pVertexInputState = &presentVertexInput;
        presentInfo.pInputAssemblyState = &presentInputAssembly;
        presentInfo.pViewportState = &viewportState; // same negative-height full-window viewport
        presentInfo.pRasterizationState = &presentRaster;
        presentInfo.pMultisampleState = &presentMultisample;
        presentInfo.pDepthStencilState = &presentDepthStencil;
        presentInfo.pColorBlendState = &presentColorBlend;
        presentInfo.layout = m_presentPipelineLayout;
        presentInfo.renderPass = m_context->RenderPass(); // vk::Context's swap-chain render pass
        presentInfo.subpass = 0;
        presentInfo.basePipelineHandle = VK_NULL_HANDLE;
        presentInfo.basePipelineIndex = -1;
        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &presentInfo, nullptr, &m_presentPipeline));

        vkDestroyShaderModule(device, presentPs, nullptr);
        vkDestroyShaderModule(device, presentVs, nullptr);

        LOG_INFO("VkPipelines created (1 shader pair: blending_msaa.vs %zu B / .ps %zu B; 4x MSAA rasterizationSamples=4: opaque blend off + depth write on + cull BACK; transparent SRC_ALPHA/INV_SRC_ALPHA + ADD + depth write off + cull NONE; present: reused render_to_texture_present.hlsl, POINT+CLAMP, samples=1)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    // ---- Small helpers ----
    static VkShaderModule MakeShaderModule(VkDevice device, const std::vector<std::uint8_t>& bytes) {
        VkShaderModuleCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = bytes.size();
        info.pCode = reinterpret_cast<const std::uint32_t*>(bytes.data());
        VkShaderModule module = VK_NULL_HANDLE;
        VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
        return module;
    }

    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("no compatible memory type");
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

    // One-image transition covering the full color subresource (layout + stage/access masks). Used
    // for the MSAA color image (attachment <-> resolve source) and the resolved image (resolve
    // destination <-> sampled image).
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

    // 4x MSAA offscreen targets + render pass/framebuffer + single-sampled resolved image.
    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    VkImage m_msaaColorImage = VK_NULL_HANDLE;
    VkDeviceMemory m_msaaColorMemory = VK_NULL_HANDLE;
    VkImageView m_msaaColorView = VK_NULL_HANDLE;
    VkImage m_msaaDepthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_msaaDepthMemory = VK_NULL_HANDLE;
    VkImageView m_msaaDepthView = VK_NULL_HANDLE;
    VkImage m_resolvedImage = VK_NULL_HANDLE;
    VkDeviceMemory m_resolvedMemory = VK_NULL_HANDLE;
    VkImageView m_resolvedSampledView = VK_NULL_HANDLE;
    VkFramebuffer m_offscreenFramebuffer = VK_NULL_HANDLE;

    // Geometry (VertexPCA: POSITION float3 + COLOR float4, 28 bytes).
    VkBuffer m_cubeVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_cubeVertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;
    VkBuffer m_quadVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_quadVertexMemory = VK_NULL_HANDLE;

    // MSAA pipelines (opaque + transparent, one shader pair, one push-constant layout).
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_opaquePipeline = VK_NULL_HANDLE;
    VkPipeline m_transparentPipeline = VK_NULL_HANDLE;

    // Present pass: POINT sampler + descriptor set 0 (resolved image + sampler) + pipeline.
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_presentSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_presentDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_presentDescriptorSet = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
    std::vector<std::uint8_t> m_presentVsBytecode;
    std::vector<std::uint8_t> m_presentPsBytecode;
};

} // namespace demo