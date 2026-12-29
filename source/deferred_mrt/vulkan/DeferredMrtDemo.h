// ---------------------------------------------------------------------------
// [Deferred MRT] Vulkan example — per-frame recording (two passes)
//
// DeferredMrtResources.h creates everything once (G-buffer render pass with two color attachments
// plus depth, the albedo/normal/depth images with attachment + sampled views, framebuffer, cube
// buffers, POINT+CLAMP sampler, lighting descriptor set 0 and the two pipelines); this file
// records the two passes of every frame:
//
//   PASS 1 — G-buffer (cube -> albedo SV_Target0 + normal SV_Target1 + depth)
//     vkCmdBeginRenderPass(m_gbufferRenderPass, {albedo view, normal view, depth view}), CLEAR
//     albedo to kAlbedoClear, normal to kNormalClear and depth to 1.0, bind the G-buffer pipeline,
//     push the same 128-byte {mvp, world} as the D3D12 twin (Frame, VERTEX | FRAGMENT, offset 0),
//     bind vertex buffer 0 + uint16 index buffer, then vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0).
//     Barriers: albedo + normal COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL, and
//               depth DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL.
//
//   PASS 2 — lighting (fullscreen triangle reads the G-buffer + depth -> back buffer)
//     vkCmdBeginRenderPass(VkContext's render pass, VkContext's framebuffer(imageIndex)):
//     color format = swap chain format, loadOp CLEAR with kClearColor, finalLayout PRESENT_SRC_KHR.
//     Bind the lighting pipeline, bind descriptor set 0 (albedo, normal, depth + sampler), then
//     vkCmdDraw(cmd, 3, 1, 0, 0) — no vertex buffer, VSMain builds the triangle from gl_VertexIndex.
//     The left half of the screen shows N.L lighting from albedo+normal; the right half visualizes
//     linearized depth sampled as gDepth (t2).
//     Barriers: albedo + normal SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL, and
//               depth SHADER_READ_ONLY_OPTIMAL -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL (ready for the
//               next frame's G-buffer pass).
//
// Why each barrier exists:
//   The G-buffer images are render targets in pass 1 and sampled images in pass 2 of the SAME
//   frame. Vulkan's render pass only performs layout transitions for its own attachments, and the
//   sampled images are NOT attachments of the lighting pass (VkContext's render pass has a single
//   swap-chain color attachment), so every transition between "written as attachment" and "read by
//   the sampler" must be an explicit VkImageMemoryBarrier:
//     * after pass 1, colors: oldLayout COLOR_ATTACHMENT_OPTIMAL -> newLayout SHADER_READ_ONLY_OPTIMAL,
//       srcStage COLOR_ATTACHMENT_OUTPUT / srcAccess COLOR_ATTACHMENT_WRITE ->
//       dstStage FRAGMENT_SHADER / dstAccess SHADER_READ. The layout matches the descriptor's
//       imageLayout field, and the access mask makes the attachment writes visible to sampling.
//     * after pass 1, depth: oldLayout DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> newLayout
//       SHADER_READ_ONLY_OPTIMAL, srcStage LATE_FRAGMENT_TESTS / srcAccess
//       DEPTH_STENCIL_ATTACHMENT_WRITE -> dstStage FRAGMENT_SHADER / dstAccess SHADER_READ.
//       Depth is written during the fragment-tests stage (LATE_FRAGMENT_TESTS), unlike the color
//       attachment writes (COLOR_ATTACHMENT_OUTPUT) — D3D12 hides that behind DEPTH_WRITE.
//     * after pass 2, colors: the write-after-read ordering (next frame's pass 1 may only overwrite
//       after this frame's sampling finished), oldLayout SHADER_READ_ONLY_OPTIMAL -> newLayout
//       COLOR_ATTACHMENT_OPTIMAL, srcStage FRAGMENT_SHADER / srcAccess SHADER_READ ->
//       dstStage COLOR_ATTACHMENT_OUTPUT / dstAccess COLOR_ATTACHMENT_WRITE. It also restores the
//       layout the G-buffer render pass's initialLayout (COLOR_ATTACHMENT_OPTIMAL) expects.
//     * after pass 2, depth: oldLayout SHADER_READ_ONLY_OPTIMAL -> newLayout
//       DEPTH_STENCIL_ATTACHMENT_OPTIMAL, srcStage FRAGMENT_SHADER / srcAccess SHADER_READ ->
//       dstStage EARLY_FRAGMENT_TESTS | LATE_FRAGMENT_TESTS / dstAccess
//       DEPTH_STENCIL_ATTACHMENT_READ | DEPTH_STENCIL_ATTACHMENT_WRITE (depth test reads, depth
//       write mask writes during pass 1).
//   The back buffer needs no manual barrier: VkContext's render pass handles PRESENT_SRC_KHR <->
//   color attachment layout itself (D3D12 transitions PRESENT <-> RENDER_TARGET by hand).
//
// Draw calls per frame: 2 (one vkCmdDrawIndexed for the cube in the G-buffer pass, one vkCmdDraw
// for the fullscreen lighting triangle).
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
#include "DeferredMrtResources.h"
#include "VkCheck.h"

namespace demo {

class DeferredMrtDemo {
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
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        // Same camera / animation / MVP assembly as the D3D12 twin (and depth_test), in the same
        // association order, so the frozen screenshot shows the same cube pose down to the bits
        // of the uploaded matrices:
        //   world = RotateY(time * 0.8) * RotateX(time * 0.48),  view = LookAt(...),  mvp = P * (V * W)
        // world is also pushed to PSMain, which rotates the reconstructed cube face normal with it.
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        FrameData frameData{};
        frameData.mvp = common::Multiply(projection, common::Multiply(view, world));
        frameData.world = world;

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // ===================================================================
        // PASS 1: draw the cube into the G-buffer (albedo + normal MRTs + D32 depth)
        // ===================================================================
        // Three clear values in the G-buffer render pass's attachment order: [0] albedo,
        // [1] normal, [2] depth. Same values the D3D12 twin clears with.
        VkClearValue gbufferClears[3]{};
        gbufferClears[0].color.float32[0] = DeferredMrtResources::kAlbedoClear[0];
        gbufferClears[0].color.float32[1] = DeferredMrtResources::kAlbedoClear[1];
        gbufferClears[0].color.float32[2] = DeferredMrtResources::kAlbedoClear[2];
        gbufferClears[0].color.float32[3] = DeferredMrtResources::kAlbedoClear[3];
        gbufferClears[1].color.float32[0] = DeferredMrtResources::kNormalClear[0];
        gbufferClears[1].color.float32[1] = DeferredMrtResources::kNormalClear[1];
        gbufferClears[1].color.float32[2] = DeferredMrtResources::kNormalClear[2];
        gbufferClears[1].color.float32[3] = DeferredMrtResources::kNormalClear[3];
        gbufferClears[2].depthStencil.depth = 1.0f;
        gbufferClears[2].depthStencil.stencil = 0;

        VkRenderPassBeginInfo gbufferPass{};
        gbufferPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        gbufferPass.renderPass = m_resources.GbufferRenderPass();
        gbufferPass.framebuffer = m_resources.GbufferFramebuffer(); // {albedo view, normal view, depth view}
        gbufferPass.renderArea.offset = {0, 0};
        gbufferPass.renderArea.extent = extent;
        gbufferPass.clearValueCount = 3;
        gbufferPass.pClearValues = gbufferClears;

        vkCmdBeginRenderPass(cmd, &gbufferPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.GbufferPipeline());

        // Push this frame's {mvp, world} (D3D12: SetGraphicsRoot32BitConstants(0, 32, &frame, 0)).
        // The push constant range covers VERTEX | FRAGMENT because both stages read b0.
        vkCmdPushConstants(cmd, m_resources.GbufferPipelineLayout(),
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(frameData), &frameData);

        // Binding 0 = the 8-vertex cube (VertexPC, stride 24 in the pipeline's vertex input).
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);

        // 36 indices -> 12 triangles of one cube (D3D12: DrawIndexedInstanced(36, 1, 0, 0, 0)).
        // The pixel shader writes SV_Target0 = albedo and SV_Target1 = encoded world normal.
        vkCmdDrawIndexed(cmd, DeferredMrtResources::kCubeIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // The G-buffer images were just written as attachments; pass 2 samples them, so transition
        // all three to SHADER_READ_ONLY_OPTIMAL (D3D12: RENDER_TARGET -> PIXEL_SHADER_RESOURCE for
        // albedo + normal, DEPTH_WRITE -> PIXEL_SHADER_RESOURCE for depth).
        const VkImage gbufferColorImages[DeferredMrtResources::kGbufferTargetCount] = {
            m_resources.GbufferColorImage(0), // albedo
            m_resources.GbufferColorImage(1), // normal
        };
        for (uint32_t i = 0; i < DeferredMrtResources::kGbufferTargetCount; ++i) {
            m_resources.RecordColorBarrier(cmd, gbufferColorImages[i],
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        m_resources.RecordDepthBarrier(cmd,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // ===================================================================
        // PASS 2: lighting — fullscreen triangle reads G-buffer + depth -> back buffer
        // ===================================================================
        // VkContext's own render pass + framebuffer for the acquired swap chain image: color-only,
        // loadOp CLEAR (clear value kClearColor, same as D3D12's ClearRenderTargetView), finalLayout
        // PRESENT_SRC_KHR. The back buffer's layout transition is part of this render pass.
        VkClearValue backBufferClear{};
        backBufferClear.color.float32[0] = common::kClearColor[0];
        backBufferClear.color.float32[1] = common::kClearColor[1];
        backBufferClear.color.float32[2] = common::kClearColor[2];
        backBufferClear.color.float32[3] = common::kClearColor[3];

        VkRenderPassBeginInfo lightingPass{};
        lightingPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        lightingPass.renderPass = m_context->RenderPass();
        lightingPass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        lightingPass.renderArea.offset = {0, 0};
        lightingPass.renderArea.extent = extent;
        lightingPass.clearValueCount = 1;
        lightingPass.pClearValues = &backBufferClear;

        vkCmdBeginRenderPass(cmd, &lightingPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.LightingPipeline());

        // Descriptor set 0 = { binding 0: albedo sampled image, binding 1: normal sampled image,
        // binding 2: depth sampled image, binding 3: sampler }.
        // The set was written once in Init; binding state is per command buffer, so it is re-bound
        // every frame (D3D12 binds its SRV descriptor table per frame for the same reason).
        const VkDescriptorSet lightingSet = m_resources.LightingDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_resources.LightingPipelineLayout(), 0, 1, &lightingSet, 0, nullptr);

        // No vertex or index buffer bound: VSMain turns gl_VertexIndex 0..2 into a fullscreen
        // triangle (D3D12: DrawInstanced(3, 1, 0, 0) with an empty input layout).
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        // Put the G-buffer images back into their attachment layouts so the next frame's pass 1
        // can draw into them again. Issued after the lighting draw that sampled them, the order is:
        // write (pass 1) -> read (pass 2) -> write (next frame). D3D12:
        // PIXEL_SHADER_RESOURCE -> RENDER_TARGET (albedo/normal) and -> DEPTH_WRITE (depth).
        for (uint32_t i = 0; i < DeferredMrtResources::kGbufferTargetCount; ++i) {
            m_resources.RecordColorBarrier(cmd, gbufferColorImages[i],
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        }
        m_resources.RecordDepthBarrier(cmd,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)
    DeferredMrtResources m_resources;
};

} // namespace demo