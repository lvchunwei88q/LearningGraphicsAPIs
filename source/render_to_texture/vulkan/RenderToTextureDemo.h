// ---------------------------------------------------------------------------
// [Render To Texture] Vulkan example — per-frame recording (two passes)
//
// RenderToTextureResources.h creates everything once (offscreen render pass + color/depth images,
// attachment/sampled views, framebuffer, cube buffers, POINT+CLAMP sampler, descriptor set 0 and
// the two pipelines); this file records the two passes of every frame:
//
//   PASS 1 — scene -> offscreen texture
//     vkCmdBeginRenderPass(m_offscreenRenderPass, {attachment view, depth view}), CLEAR color to
//     kClearColor + depth to 1.0, bind the scene pipeline, push the same 64-byte mvp as depth_test
//     (Transform.mvp, VERTEX, offset 0), bind vertex buffer 0 + uint16 index buffer, then
//     vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0).
//     Barrier: offscreen color COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL.
//
//   PASS 2 — offscreen texture -> back buffer
//     vkCmdBeginRenderPass(VkContext's render pass, VkContext's framebuffer(imageIndex)):
//     color format = swap chain format, loadOp CLEAR with kClearColor (the same clear D3D12 does
//     on the back buffer; the fullscreen triangle overwrites every pixel anyway), finalLayout
//     PRESENT_SRC_KHR. Bind the present pipeline, bind descriptor set 0 (sampled image + sampler),
//     then vkCmdDraw(cmd, 3, 1, 0, 0) — no vertex buffer, VSMain builds the triangle from
//     gl_VertexIndex (SV_VertexID).
//     Barrier: offscreen color SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL (ready for
//     next frame's pass 1).
//
// Why each barrier exists:
//   The offscreen color image is used as a render target attachment in pass 1 and as a sampled
//   image in pass 2 of the SAME frame. Unlike D3D12, Vulkan's render pass only performs layout
//   transitions for its own attachments (initialLayout -> subpass layout -> finalLayout), and the
//   sampled image is NOT an attachment of the present pass, so the two transitions between
//   "written as attachment" and "read by the sampler" must be explicit VkImageMemoryBarriers:
//     * after pass 1: oldLayout COLOR_ATTACHMENT_OPTIMAL -> newLayout SHADER_READ_ONLY_OPTIMAL,
//       srcStage COLOR_ATTACHMENT_OUTPUT / srcAccess COLOR_ATTACHMENT_WRITE ->
//       dstStage FRAGMENT_SHADER / dstAccess SHADER_READ. The layout matches the descriptor's
//       imageLayout field, and the access mask makes the attachment writes visible to sampling.
//     * after pass 2: oldLayout SHADER_READ_ONLY_OPTIMAL -> newLayout COLOR_ATTACHMENT_OPTIMAL,
//       srcStage FRAGMENT_SHADER / srcAccess SHADER_READ ->
//       dstStage COLOR_ATTACHMENT_OUTPUT / dstAccess COLOR_ATTACHMENT_WRITE. This is the
//       write-after-read ordering: next frame's scene pass may only overwrite the image after this
//       frame's sampling finished. It also restores the layout the offscreen render pass's
//       initialLayout (COLOR_ATTACHMENT_OPTIMAL) expects.
//   The back buffer needs no manual barrier: VkContext's render pass handles PRESENT_SRC_KHR <->
//   color attachment layout itself (D3D12 transitions PRESENT <-> RENDER_TARGET by hand).
//   The offscreen depth image is only ever a depth attachment inside pass 1 (initialLayout
//   UNDEFINED, loadOp CLEAR, storeOp DONT_CARE), so it needs no per-frame barrier — exactly like
//   depth_test's depth buffer.
//
// Draw calls per frame: 2 (one vkCmdDrawIndexed for the cube, one vkCmdDraw for the fullscreen
// present triangle).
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
#include "RenderToTextureResources.h"
#include "VkCheck.h"

namespace demo {

class RenderToTextureDemo {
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
        // of the uploaded matrix:
        //   world = RotateY(time * 0.8) * RotateX(time * 0.48),  view = LookAt(...),  mvp = P * (V * W)
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // ===================================================================
        // PASS 1: draw the cube into the offscreen RGBA8 image (+ offscreen D32 depth)
        // ===================================================================
        // Two clear values in the offscreen render pass's attachment order: [0] color, [1] depth.
        VkClearValue offscreenClears[2]{};
        offscreenClears[0].color.float32[0] = common::kClearColor[0];
        offscreenClears[0].color.float32[1] = common::kClearColor[1];
        offscreenClears[0].color.float32[2] = common::kClearColor[2];
        offscreenClears[0].color.float32[3] = common::kClearColor[3];
        offscreenClears[1].depthStencil.depth = 1.0f;
        offscreenClears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo scenePass{};
        scenePass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        scenePass.renderPass = m_resources.OffscreenRenderPass();
        scenePass.framebuffer = m_resources.OffscreenFramebuffer(); // {attachment view, depth view}
        scenePass.renderArea.offset = {0, 0};
        scenePass.renderArea.extent = extent;
        scenePass.clearValueCount = 2;
        scenePass.pClearValues = offscreenClears;

        vkCmdBeginRenderPass(cmd, &scenePass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.ScenePipeline());

        // Push this frame's mvp (D3D12: SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)).
        vkCmdPushConstants(cmd, m_resources.ScenePipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(transform), &transform);

        // Binding 0 = the 8-vertex cube (VertexPC, stride 24 in the pipeline's vertex input).
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);

        // 36 indices -> 12 triangles of one cube (D3D12: DrawIndexedInstanced(36, 1, 0, 0, 0)).
        vkCmdDrawIndexed(cmd, RenderToTextureResources::kCubeIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // The offscreen image was just written as a color attachment; pass 2 samples it, so
        // transition COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL (D3D12:
        // RENDER_TARGET -> PIXEL_SHADER_RESOURCE).
        m_resources.RecordOffscreenBarrier(cmd,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // ===================================================================
        // PASS 2: present the offscreen texture to the back buffer
        // ===================================================================
        // VkContext's own render pass + framebuffer for the acquired swap chain image: color-only,
        // loadOp CLEAR (clear value kClearColor, same as D3D12's ClearRenderTargetView), finalLayout
        // PRESENT_SRC_KHR. The back buffer's layout transition is part of this render pass.
        VkClearValue backBufferClear{};
        backBufferClear.color.float32[0] = common::kClearColor[0];
        backBufferClear.color.float32[1] = common::kClearColor[1];
        backBufferClear.color.float32[2] = common::kClearColor[2];
        backBufferClear.color.float32[3] = common::kClearColor[3];

        VkRenderPassBeginInfo presentPass{};
        presentPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        presentPass.renderPass = m_context->RenderPass();
        presentPass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        presentPass.renderArea.offset = {0, 0};
        presentPass.renderArea.extent = extent;
        presentPass.clearValueCount = 1;
        presentPass.pClearValues = &backBufferClear;

        vkCmdBeginRenderPass(cmd, &presentPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipeline());

        // Descriptor set 0 = { binding 0: offscreen sampled image, binding 1: sampler }.
        // The set was written once in Init; binding state is per command buffer, so it is re-bound
        // every frame (D3D12 binds its SRV descriptor table per frame for the same reason).
        const VkDescriptorSet presentSet = m_resources.PresentDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_resources.PresentPipelineLayout(), 0, 1, &presentSet, 0, nullptr);

        // No vertex or index buffer bound: VSMain turns gl_VertexIndex 0..2 into a fullscreen
        // triangle (D3D12: DrawInstanced(3, 1, 0, 0) with an empty input layout).
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        // Offscreen image goes back to COLOR_ATTACHMENT_OPTIMAL so the next frame's pass 1 can draw
        // into it again. Issued after the present draw that sampled it, the order is:
        // write (pass 1) -> read (pass 2) -> write (next frame). D3D12:
        // PIXEL_SHADER_RESOURCE -> RENDER_TARGET.
        m_resources.RecordOffscreenBarrier(cmd,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)
    RenderToTextureResources m_resources;
};

} // namespace demo