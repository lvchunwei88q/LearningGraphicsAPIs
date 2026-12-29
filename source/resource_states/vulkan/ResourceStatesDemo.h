// ---------------------------------------------------------------------------
// [Resource States] Vulkan example — per-frame recording of the full layout cycle
//
// One offscreen R8G8B8A8_UNORM image ("offscreen") walks this exact sequence every frame, and
// every transition is logged as
//   [STATE] offscreen: <from> -> <to>
// (five lines per frame, in this exact order — same shape as D3D12, with the Vulkan layout names
//  in place of the D3D12_RESOURCE_STATES names):
//
//   1. COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//        (D3D12: RENDER_TARGET -> PIXEL_SHADER_RESOURCE)
//        pass 1 rendered the depth_test rotating cube into offscreen (with a D32_SFLOAT depth
//        attachment). Display pass 1 binds offscreen as a sampled image (set 0 binding 0, t0) and
//        writes inverted colors (1 - rgb) to the back buffer.
//   2. SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL
//        (D3D12: PIXEL_SHADER_RESOURCE -> COPY_SOURCE)
//        blit offscreen -> copyTarget with vkCmdCopyImage. copyTarget stays TRANSFER_DST_OPTIMAL
//        forever (it is never rendered to or sampled), so it needs no per-frame transition.
//   3. TRANSFER_SRC_OPTIMAL -> GENERAL
//        (D3D12: COPY_SOURCE -> UNORDERED_ACCESS)
//        compute shader tints offscreen in place through u0 (storage image, set 0 binding 0):
//        rgb = rgb * 0.8 + (0.10, 0.04, 0.0). Vulkan uses VK_IMAGE_LAYOUT_GENERAL for a storage
//        image (D3D12: UNORDERED_ACCESS state).
//   4. GENERAL -> SHADER_READ_ONLY_OPTIMAL
//        (D3D12: UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE)
//        final display samples offscreen again (same display pipeline) and overwrites the back
//        buffer; the captured frozen frame therefore shows the compute-tinted result.
//   5. SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL
//        (D3D12: PIXEL_SHADER_RESOURCE -> RENDER_TARGET)
//        returns offscreen to its initial layout for the next frame's pass 1.
//
// The back buffer is handled by VkContext's render pass (initialLayout UNDEFINED, loadOp CLEAR,
// finalLayout PRESENT_SRC_KHR at the end of the frame); the D3D12 twin transitions it
// PRESENT -> RENDER_TARGET -> PRESENT explicitly. Neither is counted in the five [STATE] lines.
// Depth stays DEPTH_STENCIL_ATTACHMENT_OPTIMAL (D3D12: DEPTH_WRITE) and copyTarget stays
// TRANSFER_DST_OPTIMAL (D3D12: COPY_DEST) for the whole run.
//
// Why each barrier exists:
//   Vulkan tracks an image's layout, and each use requires a specific layout: color attachment
//   (COLOR_ATTACHMENT_OPTIMAL), sampled image (SHADER_READ_ONLY_OPTIMAL), transfer source
//   (TRANSFER_SRC_OPTIMAL), storage image (GENERAL). The validation layers report any mismatch
//   between the layout an image actually has and the one a descriptor / command expects. The
//   reverse transition at the end closes the cycle.
//
// Recorded per frame: 3 draws (scene cube, display 1, final display) + 1 vkCmdDispatch(160, 90, 1)
// + 1 vkCmdCopyImage + 5 explicit layout transitions (+ 1 compute->fragment memory barrier after
// the dispatch, which is not a layout change and therefore not a [STATE] line).
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "Log.h"
#include "ResourceStatesResources.h"
#include "VkCheck.h"

namespace demo {

class ResourceStatesDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time drives the cube rotation exactly like depth_test (--freeze-time pins it).
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown(vk::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    // Issue one layout transition on the offscreen image and log it in the fixed format:
    //   [STATE] <resource>: <from> -> <to>
    // The Vulkan twin of D3D12's Transition() helper (log + ResourceBarrier) in ResourceStatesDemo.h.
    static void Transition(VkCommandBuffer cmd, VkImage image, const char* resourceName,
                           VkImageLayout before, VkImageLayout after,
                           VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                           VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
        LOG_INFO("[STATE] %s: %s -> %s", resourceName,
                 ResourceStatesResources::LayoutName(before),
                 ResourceStatesResources::LayoutName(after));
        ResourceStatesResources::RecordColorTransition(cmd, image, before, after, srcStage, srcAccess,
                                                       dstStage, dstAccess);
    }

    // Display pass ("display 1" and the final display): fullscreen triangle samples offscreen
    // through the display descriptor set and writes the inverted texel to the back buffer.
    // Uses VkContext's own render pass + framebuffer(imageIndex) (swap chain format, loadOp CLEAR
    // with kClearColor, finalLayout PRESENT_SRC_KHR). D3D12 counterpart: DrawDisplay().
    void DrawDisplay(VkCommandBuffer cmd, const vk::Frame& frame) {
        const VkExtent2D extent = m_context->Extent();
        VkClearValue clear{};
        clear.color.float32[0] = common::kClearColor[0];
        clear.color.float32[1] = common::kClearColor[1];
        clear.color.float32[2] = common::kClearColor[2];
        clear.color.float32[3] = common::kClearColor[3];

        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_context->RenderPass();
        pass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = extent;
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.DisplayPipeline());
        // Descriptor set 0 = { binding 0: offscreen sampled view, binding 1: POINT+CLAMP sampler }.
        // Re-bound for each display pass because binding state is recorded per command buffer.
        const VkDescriptorSet displaySet = m_resources.DisplayDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_resources.DisplayPipelineLayout(), 0, 1, &displaySet, 0, nullptr);
        // No vertex or index buffer bound: VSMain turns gl_VertexIndex 0..2 into a fullscreen
        // triangle (D3D12: DrawInstanced(3, 1, 0, 0)).
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
    }

    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        const VkExtent2D extent = m_context->Extent();
        const VkImage offscreen = m_resources.OffscreenImage();
        const VkImage copyTarget = m_resources.CopyTargetImage();

        // ===================================================================
        // PASS 1: scene -> offscreen texture (COLOR_ATTACHMENT_OPTIMAL) + depth
        // ===================================================================
        // Same camera / animation / MVP assembly as depth_test (and the D3D12 twin), so the frozen
        // cube pose matches before the display inversion and the compute tint.
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkClearValue sceneClears[2]{};
        sceneClears[0].color.float32[0] = common::kClearColor[0]; // offscreen clear (kClearColor)
        sceneClears[0].color.float32[1] = common::kClearColor[1];
        sceneClears[0].color.float32[2] = common::kClearColor[2];
        sceneClears[0].color.float32[3] = common::kClearColor[3];
        sceneClears[1].depthStencil.depth = 1.0f;                 // depth clear 1.0
        sceneClears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo scenePass{};
        scenePass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        scenePass.renderPass = m_resources.SceneRenderPass();
        scenePass.framebuffer = m_resources.SceneFramebuffer(); // {offscreen attachment view, depth view}
        scenePass.renderArea.offset = {0, 0};
        scenePass.renderArea.extent = extent;
        scenePass.clearValueCount = 2;
        scenePass.pClearValues = sceneClears;

        vkCmdBeginRenderPass(cmd, &scenePass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.ScenePipeline());
        // Push this frame's {mvp} (D3D12: SetGraphicsRoot32BitConstants(0, 16, &transform, 0)).
        vkCmdPushConstants(cmd, m_resources.ScenePipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(transform), &transform);
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, ResourceStatesResources::kCubeIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // ===================================================================
        // TRANSITION 1: COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL, display pass 1
        // ===================================================================
        // src: the scene pass wrote the color attachment (COLOR_ATTACHMENT_OUTPUT /
        // COLOR_ATTACHMENT_WRITE). dst: the display pass samples the image (FRAGMENT_SHADER /
        // SHADER_READ). The descriptor's imageLayout (SHADER_READ_ONLY_OPTIMAL) must match the
        // newLayout, otherwise the validation layer complains and sampling reads undefined data.
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        DrawDisplay(cmd, frame);

        // ===================================================================
        // TRANSITION 2: SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL, copy to second texture
        // ===================================================================
        // src: display pass 1 sampled the image (FRAGMENT_SHADER / SHADER_READ). dst: vkCmdCopyImage
        // reads it as the transfer source (TRANSFER / TRANSFER_READ).
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

        VkImageCopy region{};
        region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.srcSubresource.mipLevel = 0;
        region.srcSubresource.baseArrayLayer = 0;
        region.srcSubresource.layerCount = 1;
        region.dstSubresource = region.srcSubresource;
        region.srcOffset = {0, 0, 0};
        region.dstOffset = {0, 0, 0};
        region.extent = {extent.width, extent.height, 1};
        // copyTarget was moved once in Init to TRANSFER_DST_OPTIMAL and is never used for anything
        // else, so the layout named here is always the one it actually has (D3D12: created in
        // COPY_DEST and never transitioned).
        vkCmdCopyImage(cmd, offscreen, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       copyTarget, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        // ===================================================================
        // TRANSITION 3: TRANSFER_SRC_OPTIMAL -> GENERAL, compute tints offscreen in place
        // ===================================================================
        // src: the copy read the image (TRANSFER / TRANSFER_READ). dst: the compute shader reads
        // and writes it through the storage image u0 (COMPUTE_SHADER / SHADER_READ |
        // SHADER_WRITE) in VK_IMAGE_LAYOUT_GENERAL — the layout the compute descriptor's
        // imageLayout field names.
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        const ComputeParams computeParams{extent.width, extent.height};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resources.ComputePipeline());
        // Descriptor set 0 = { binding 0: offscreen storage view in GENERAL layout }.
        const VkDescriptorSet computeSet = m_resources.ComputeDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                m_resources.ComputePipelineLayout(), 0, 1, &computeSet, 0, nullptr);
        // Push {uint width; uint height} (D3D12: SetComputeRoot32BitConstants(0, 2, &params, 0)).
        vkCmdPushConstants(cmd, m_resources.ComputePipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(computeParams), &computeParams);
        // ceil(width/8) x ceil(height/8) x 1 groups of 8x8 threads: 1280x720 -> 160x90x1.
        vkCmdDispatch(cmd, (extent.width + ResourceStatesResources::kThreadGroupSize - 1) /
                               ResourceStatesResources::kThreadGroupSize,
                      (extent.height + ResourceStatesResources::kThreadGroupSize - 1) /
                          ResourceStatesResources::kThreadGroupSize,
                      1);

        // Compute-write -> fragment-read memory barrier (Vulkan twin of D3D12's UAV barrier):
        // it makes the storage-image writes visible to the following sampled-image reads. It does
        // not change the layout, so it is not a state transition and NOT a [STATE] line.
        {
            VkMemoryBarrier memoryBarrier{};
            memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            memoryBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &memoryBarrier, 0,
                                 nullptr, 0, nullptr);
        }

        // ===================================================================
        // TRANSITION 4: GENERAL -> SHADER_READ_ONLY_OPTIMAL, final display
        // ===================================================================
        // src: the compute shader wrote the image (COMPUTE_SHADER / SHADER_WRITE). dst: the final
        // display samples it (FRAGMENT_SHADER / SHADER_READ).
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // Second display pass overwrites the back buffer (VkContext's render pass clears, then the
        // fullscreen triangle covers the whole viewport); the captured frame shows the tinted
        // result, proving the storage-image write happened and transition 4 made it sampleable.
        DrawDisplay(cmd, frame);

        // ===================================================================
        // TRANSITION 5: SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL, closing the cycle
        // ===================================================================
        // src: the final display sampled the image (FRAGMENT_SHADER / SHADER_READ). dst: the next
        // frame's scene pass writes it as a color attachment (COLOR_ATTACHMENT_OUTPUT /
        // COLOR_ATTACHMENT_WRITE) — also restoring the scene render pass's initialLayout.
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)
    ResourceStatesResources m_resources;
};

} // namespace demo