// ---------------------------------------------------------------------------
// [Blending + MSAA] Vulkan example — per-frame recording
//
// BlendingMsaaResources.h creates everything once (4x MSAA color + depth targets, single-sampled
// resolved image, offscreen render pass + framebuffer, cube/quad buffers, POINT sampler + present
// descriptor set, opaque + transparent MSAA pipelines, fullscreen present pipeline). This file
// records one frame:
//
//   PASS 1 — opaque + transparent geometry into the 4x MSAA render pass
//     vkCmdBeginRenderPass(renderPass = m_resources.RenderPass(), framebuffer = offscreen,
//                          clear color = common::kClearColor, clear depth = 1.0)
//       bind opaque pipeline, push mvpCube (64 B, VERTEX), bind cube VB + uint16 IB,
//            vkCmdDrawIndexed(36, 1, 0, 0, 0)          -> 12 triangles, depth_test cube scaled 0.9
//       bind transparent pipeline, push mvpQuads, bind quad VB (no index buffer),
//            vkCmdDraw(30, 1, 0, 0)                    -> 5 quads * 2 triangles, far -> near
//     vkCmdEndRenderPass
//
//   RESOLVE + PRESENT — 4x MSAA color -> resolved image -> swap chain
//     BARRIER 1: MSAA color     COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL   (D3D12: RENDER_TARGET  -> RESOLVE_SOURCE)
//     vkCmdResolveImage(MSAA color -> resolved single-sampled RGBA8 image)         (D3D12: ResolveSubresource)
//     BARRIER 2: resolved image TRANSFER_DST_OPTIMAL     -> SHADER_READ_ONLY_OPTIMAL (present pass reads it)
//     BARRIER 3: MSAA color     TRANSFER_SRC_OPTIMAL     -> COLOR_ATTACHMENT_OPTIMAL (D3D12: RESOLVE_SOURCE -> RENDER_TARGET)
//     present pass: vk::Context's swap-chain render pass + fullscreen present pipeline sampling
//                   the resolved image POINT + CLAMP, vkCmdDraw(3, 1, 0, 0)
//     BARRIER 4: resolved image SHADER_READ_ONLY_OPTIMAL -> TRANSFER_DST_OPTIMAL   (next frame's resolve target)
//     vkEndCommandBuffer -> m_context->EndFrame(frame) (submit + present + optional --screenshot copy)
//
// Why each barrier is needed (D3D12 twin in source/blending_msaa/d3d12/BlendingMsaaDemo.h):
//   * BARRIER 1: the render pass left the 4x color image in COLOR_ATTACHMENT_OPTIMAL; vkCmdResolveImage
//     reads it as transfer source (spec: srcImageLayout must be TRANSFER_SRC_OPTIMAL or GENERAL) and
//     its COLOR_ATTACHMENT_WRITE writes must be made visible to the TRANSFER read.
//   * BARRIER 2: the resolve wrote the single-sampled image as TRANSFER_DST; the fragment shader of the
//     present pass samples it, so it must move to SHADER_READ_ONLY_OPTIMAL (the layout the descriptor
//     set declares) and the TRANSFER_WRITE must be visible to SHADER_READ.
//   * BARRIER 3: the next frame's render pass declares the MSAA color initialLayout as
//     COLOR_ATTACHMENT_OPTIMAL, so the image returns from TRANSFER_SRC_OPTIMAL (D3D12 barrier 4).
//   * BARRIER 4: the next frame's vkCmdResolveImage writes the resolved image as TRANSFER_DST, so it
//     goes back from SHADER_READ_ONLY_OPTIMAL to TRANSFER_DST_OPTIMAL (the "return to initial state"
//     barrier, matching D3D12's fourth barrier for the MSAA color in spirit).
//   Depth needs no barrier: it stays inside the render pass (loadOp CLEAR, storeOp DONT_CARE).
//   Swap-chain image needs no manual barrier: vk::Context's render pass transitions it
//   UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL -> PRESENT_SRC_KHR.
//
// Note on the D3D12 twin's four barriers: D3D12 resolves straight into the swap-chain back buffer
// (PRESENT -> RESOLVE_DEST -> PRESENT), so its back-buffer barriers 2 and 3 have no Vulkan twin here
// (the swap chain image is only touched as a COLOR_ATTACHMENT by the present pass). Vulkan's extra
// step is the single-sampled intermediate image and the fullscreen POINT present that copies it 1:1
// onto the swap chain — see the long comment at the top of BlendingMsaaResources.h for why.
//
// Per-frame work: 1 indexed draw (36 indices) + 1 non-indexed draw (30 vertices) + 1 resolve + 1 fullscreen triangle.
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include "VkContext.h"

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "VkCheck.h"
#include "BlendingMsaaResources.h"

namespace demo {

class BlendingMsaaDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time drives the opaque cube rotation (--freeze-time pins the phase for screenshots).
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitIdle(); releases demo-owned GPU resources.
    void Shutdown(vk::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain out of date: frame is void, just skip it (fixed-size window: should not happen)
        }
        VkCommandBuffer cmd = frame.cmd;
        const VkExtent2D extent = m_context->Extent();

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(cmd, &beginInfo));

        // Per-frame matrices — identical expressions and order to the D3D12 twin, so the floats are
        // bit-identical. The cube spins around Y and tilts around X; the quads are static world-space
        // billboards viewed through P*V.
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = CameraView();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = CameraProjection(aspect);
        const common::float4x4 mvpCube = common::Multiply(projection, common::Multiply(view, world));
        const common::float4x4 mvpQuads = common::Multiply(projection, view);

        // ===================================================================
        // PASS 1: 4x MSAA render pass — clear color + depth, draw opaque cube, draw transparent quads
        // ===================================================================
        VkClearValue clears[2]{};
        clears[0].color.float32[0] = common::kClearColor[0];
        clears[0].color.float32[1] = common::kClearColor[1];
        clears[0].color.float32[2] = common::kClearColor[2];
        clears[0].color.float32[3] = common::kClearColor[3];
        clears[1].depthStencil.depth = 1.0f;
        clears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo msaaPass{};
        msaaPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        msaaPass.renderPass = m_resources.RenderPass();
        msaaPass.framebuffer = m_resources.OffscreenFramebuffer();
        msaaPass.renderArea.offset = {0, 0};
        msaaPass.renderArea.extent = extent;
        msaaPass.clearValueCount = 2; // [0] MSAA color, [1] MSAA depth
        msaaPass.pClearValues = clears;
        // loadOp CLEAR on both attachments does what D3D12's ClearRenderTargetView + ClearDepthStencilView
        // do; the viewport/scissor are static state baked into the pipelines.
        vkCmdBeginRenderPass(cmd, &msaaPass, VK_SUBPASS_CONTENTS_INLINE);

        const VkDeviceSize vbOffset = 0;

        // -------- PASS 1: opaque cube (blend OFF, depth LESS + write ON, cull BACK) --------
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.OpaquePipeline());
        // b0 mvp: D3D12 SetGraphicsRoot32BitConstants(0, 16, &mvpCube, 0) <-> push constants (64 B, VERTEX)
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(TransformData), &mvpCube);
        const VkBuffer cubeVb = m_resources.CubeVertexBuffer();
        vkCmdBindVertexBuffers(cmd, 0, 1, &cubeVb, &vbOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.CubeIndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, BlendingMsaaResources::kCubeIndexCount, 1, 0, 0, 0);

        // -------- PASS 2: transparent quads (blend SRC_ALPHA/INV_SRC_ALPHA + ADD, depth LESS + write OFF, cull NONE) --------
        // Swapping only the pipeline changes the fixed-function state: shader pair, VertexPCA input and
        // the push constant block stay identical. The quads are world-space, so mvp = P*V.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.TransparentPipeline());
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(TransformData), &mvpQuads);
        const VkBuffer quadVb = m_resources.QuadVertexBuffer();
        vkCmdBindVertexBuffers(cmd, 0, 1, &quadVb, &vbOffset);
        // No index buffer: 30 vertices = 5 quads * 2 triangles, stored and drawn far -> near.
        vkCmdDraw(cmd, BlendingMsaaResources::kQuadVertexCount, 1, 0, 0);

        vkCmdEndRenderPass(cmd);

        // ===================================================================
        // Resolve 4x MSAA color -> single-sampled resolved image, then present it to the swap chain
        // ===================================================================

        // BARRIER 1: MSAA color leaves the render-pass layout and becomes the resolve source.
        // (D3D12 BARRIER 1: RENDER_TARGET -> RESOLVE_SOURCE on the MSAA color texture.)
        m_resources.RecordMsaaColorBarrier(cmd,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

        // vkCmdResolveImage averages the 4 samples of every pixel into the single-sampled image.
        // Layouts must be TRANSFER_SRC_OPTIMAL (src) / TRANSFER_DST_OPTIMAL (dst); both subresources
        // are color aspect, mip 0, layer 0, layerCount 1, full extent.
        VkImageResolve region{};
        region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.srcSubresource.mipLevel = 0;
        region.srcSubresource.baseArrayLayer = 0;
        region.srcSubresource.layerCount = 1;
        region.dstSubresource = region.srcSubresource;
        region.extent = {extent.width, extent.height, 1};
        vkCmdResolveImage(cmd,
                          m_resources.MsaaColorImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          m_resources.ResolvedImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          1, &region);

        // BARRIER 2: resolved image becomes a sampled image for the present pass (the layout the
        // descriptor set was written with), and the resolve writes are made visible to the shader.
        m_resources.RecordResolvedBarrier(cmd,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // BARRIER 3: MSAA color goes back to the attachment layout for the next frame's render pass.
        // (D3D12 BARRIER 4: RESOLVE_SOURCE -> RENDER_TARGET.)
        m_resources.RecordMsaaColorBarrier(cmd,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

        // PRESENT pass: vk::Context's own render pass writes the swap-chain image (single-sampled).
        // Its loadOp CLEAR uses kClearColor; the fullscreen triangle then covers every pixel.
        VkClearValue presentClear{};
        presentClear.color.float32[0] = common::kClearColor[0];
        presentClear.color.float32[1] = common::kClearColor[1];
        presentClear.color.float32[2] = common::kClearColor[2];
        presentClear.color.float32[3] = common::kClearColor[3];
        VkRenderPassBeginInfo presentPass{};
        presentPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        presentPass.renderPass = m_context->RenderPass();
        presentPass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        presentPass.renderArea.offset = {0, 0};
        presentPass.renderArea.extent = extent;
        presentPass.clearValueCount = 1;
        presentPass.pClearValues = &presentClear;
        vkCmdBeginRenderPass(cmd, &presentPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipeline());
        const VkDescriptorSet presentSet = m_resources.PresentDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipelineLayout(),
                                0, 1, &presentSet, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        // BARRIER 4: the resolved image returns to its resolve-destination layout for the next frame.
        m_resources.RecordResolvedBarrier(cmd,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner
    BlendingMsaaResources m_resources;
};

} // namespace demo