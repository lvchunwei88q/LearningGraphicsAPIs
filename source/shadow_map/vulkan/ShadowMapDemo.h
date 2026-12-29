// ---------------------------------------------------------------------------
// [Shadow Map] Vulkan example — per-frame recording (two passes, 4 draws each)
//
// ShadowMapResources.h creates everything once (shadow map + views + render passes, scene depth,
// geometry, comparison sampler + descriptor set, pipeline layout + shadow/main pipelines); this
// file records one frame:
//
//   PASS 1 — shadow pass: scene depth FROM THE LIGHT into the 1024x1024 shadow map
//     barrier  : shadow map -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL (UNDEFINED on frame 1,
//                SHADER_READ_ONLY_OPTIMAL on every later frame)
//     begin render pass (shadowRenderPass, clear depth 1.0, no color attachment), viewport 1024x1024
//     bind shadow pipeline + vertex/index buffer, push b0 {viewProj, lightViewProj, world} per object
//     for each object: vkCmdDrawIndexed(indexCount, 1, firstIndex, 0, 0)
//     end render pass
//     barrier  : shadow map DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//                (the main pass samples it through set 0)
//
//   PASS 2 — main pass: camera view, shadow map sampled with 3x3 PCF
//     begin render pass (mainRenderPass, clear color + depth 1.0, swap-chain color + scene depth)
//     bind main pipeline + descriptor set 0 (shadow map sampled image + comparison sampler)
//     bind vertex/index buffer, push b0 per object
//     for each object: vkCmdDrawIndexed(indexCount, 1, firstIndex, 0, 0)
//     end render pass
//
// Total: 8 indexed draws per frame (4 shadow + 4 main) and, after frame 1, two shadow-map layout
// transitions per frame (write -> read, read -> write), the same count as the D3D12 twin.
// Both passes bind the SAME vertex/index buffers and the SAME per-object constants, so the depth
// stored in the shadow map is exactly the depth of what the camera sees.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "Log.h"
#include "VkCheck.h"
#include "VkContext.h"
#include "ShadowMapResources.h"

namespace demo {

class ShadowMapDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        m_lightViewProj = LightViewProjection(); // constant for the whole run: the light rig never moves
    }

    // info.time drives the cube rotation exactly like depth_test (--freeze-time pins it).
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitIdle(); only the demo-owned resources are released here.
    void Shutdown(vk::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        // ---- per-object world matrices (identical in the D3D12 twin) ----
        //   0 ground        : identity (vertices are already in world space)
        //   1 rotating cube : Translate(0, 1, 0) * RotateY(time * 0.8)  -> spins around Y on the ground
        //   2 pillar        : Translate(-2.4, 1.5, 0.4)
        //   3 low box       : Translate(2.4, 0.6, -1.4)
        const float angle = time * 0.8f;
        const common::float4x4 worlds[4] = {
            common::Identity(),
            common::Multiply(Translation(0.0f, 1.0f, 0.0f), common::RotateY(angle)),
            Translation(-2.4f, 1.5f, 0.4f),
            Translation(2.4f, 0.6f, -1.4f),
        };

        // ---- camera (identical in the D3D12 twin): a bit above and to the right of the scene ----
        const common::float4x4 view = common::LookAt(
            {4.5f, 4.5f, 6.5f}, {0.0f, 0.8f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 viewProj = common::Multiply(projection, view);

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        const ShadowSceneData& scene = m_resources.Scene();
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;

        // ===================================================================
        // PASS 1 — shadow pass: depth from the light into the shadow map
        // ===================================================================
        // Move the shadow map to the attachment layout. On frame 1 the image is still UNDEFINED;
        // later frames arrive here after the main pass left it in SHADER_READ_ONLY_OPTIMAL.
        RecordShadowMapBarrier(cmd,
                               m_shadowMapEverWritten ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                      : VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                               m_shadowMapEverWritten ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                      : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               m_shadowMapEverWritten ? VK_ACCESS_SHADER_READ_BIT : 0,
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

        VkClearValue shadowClear{};
        shadowClear.depthStencil.depth = 1.0f; // 1.0 = farthest from the light
        shadowClear.depthStencil.stencil = 0;

        VkRenderPassBeginInfo shadowPass{};
        shadowPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        shadowPass.renderPass = m_resources.ShadowRenderPass();
        shadowPass.framebuffer = m_resources.ShadowFramebuffer();
        shadowPass.renderArea.offset = {0, 0};
        shadowPass.renderArea.extent = {kShadowMapSize, kShadowMapSize};
        shadowPass.clearValueCount = 1;
        shadowPass.pClearValues = &shadowClear;

        vkCmdBeginRenderPass(cmd, &shadowPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.ShadowPipeline());
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            // 192 bytes = { viewProj, lightViewProj, world }. The shadow VS reads lightViewProj
            // and world (viewProj is simply unused here).
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT,
                               0, sizeof(constants), &constants);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            vkCmdDrawIndexed(cmd, object.indexCount, 1, object.firstIndex, 0, 0);
        }
        vkCmdEndRenderPass(cmd);

        // The main pass samples the shadow map at set 0 binding 0: move it from the depth attachment
        // layout to SHADER_READ_ONLY_OPTIMAL and make the depth writes visible to the fragment stage.
        RecordShadowMapBarrier(cmd,
                               VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                               VK_ACCESS_SHADER_READ_BIT);
        m_shadowMapEverWritten = true;

        // ===================================================================
        // PASS 2 — main pass: camera view, shadow map sampled with 3x3 PCF
        // ===================================================================
        // Attachment order matches mainRenderPass: [0] = swap-chain color, [1] = scene depth.
        VkClearValue clears[2]{};
        clears[0].color.float32[0] = common::kClearColor[0];
        clears[0].color.float32[1] = common::kClearColor[1];
        clears[0].color.float32[2] = common::kClearColor[2];
        clears[0].color.float32[3] = common::kClearColor[3];
        clears[1].depthStencil.depth = 1.0f;
        clears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo mainPass{};
        mainPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        mainPass.renderPass = m_resources.MainRenderPass();
        mainPass.framebuffer = m_resources.MainFramebuffers()[frame.imageIndex];
        mainPass.renderArea.offset = {0, 0};
        mainPass.renderArea.extent = extent;
        mainPass.clearValueCount = 2;
        mainPass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &mainPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.MainPipeline());
        // Set 0 = shadow map sampled image (binding 0) + comparison sampler (binding 1).
        const VkDescriptorSet descriptorSet = m_resources.DescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PipelineLayout(),
                                0, 1, &descriptorSet, 0, nullptr);
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            // Same 4 objects, same world matrices, same constants as the shadow pass — now with
            // the camera viewProj; the PS compares each fragment's light-space depth against the map.
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT,
                               0, sizeof(constants), &constants);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            vkCmdDrawIndexed(cmd, object.indexCount, 1, object.firstIndex, 0, 0);
        }
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // Depth-aspect image barrier for the shadow map (the color helper used by texture_sampling /
    // render_to_texture hard-codes VK_IMAGE_ASPECT_COLOR_BIT, which is invalid for D32_SFLOAT).
    void RecordShadowMapBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                                VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = m_resources.ShadowMapImage();
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner
    ShadowMapResources m_resources;
    common::float4x4 m_lightViewProj{}; // lightViewProj = Orthographic * LookAt, fixed for the whole run
    bool m_shadowMapEverWritten = false; // frame 1 transitions the shadow map from UNDEFINED
};

} // namespace demo