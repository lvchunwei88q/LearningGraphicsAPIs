// ---------------------------------------------------------------------------
// [Compute Shader] Vulkan example — per-frame recording (compute pass + present pass)
//
// ComputeShaderResources.h creates everything once (the R8G8B8A8_UNORM storage/sampled image with
// its two views, the POINT+CLAMP sampler, the compute and present descriptor sets, the compute
// pipeline and the present pipeline built from the unmodified render_to_texture_present.hlsl);
// this file records the two passes of every frame:
//
//   PASS 1 — compute: fill the storage image
//     vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ComputePipeline())
//     vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ComputePipelineLayout(), 0,
//                             1, &computeSet, 0, nullptr)            // set 0 binding 0 STORAGE_IMAGE
//     vkCmdPushConstants(cmd, ComputePipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
//                        sizeof(ComputeParams), &params)             // time, width, height, padding (16 B)
//     vkCmdDispatch(cmd, DispatchGroupsX(), DispatchGroupsY(), 1)   // 160 x 90 x 1 for 1280x720
//     Image state: GENERAL -> GENERAL. (D3D12: Dispatch(160, 90, 1), texture stays UNORDERED_ACCESS.)
//
//   BARRIER A — texture: GENERAL -> SHADER_READ_ONLY_OPTIMAL
//     REQUIRED before pass 2 samples the image through the SAMPLED_IMAGE descriptor. The compute
//     shader wrote it as a storage image; the writes (SHADER_WRITE at COMPUTE_SHADER) must be made
//     available/visible to the fragment shader's sampling reads (SHADER_READ at FRAGMENT_SHADER),
//     and the image layout must change to the one the sampled-image descriptor declares
//     (VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL). Skipping this barrier is the classic compute ->
//     graphics bug: the present pass samples stale or partially written texels and validation
//     reports a layout/hazard mismatch. (D3D12: ResourceBarrier UNORDERED_ACCESS ->
//     PIXEL_SHADER_RESOURCE.)
//
//   PASS 2 — present: draw the same texture to the back buffer
//     vkCmdBeginRenderPass(m_context->RenderPass(), m_context->Framebuffer(frame.imageIndex)):
//     VkContext's own color-only pass for the acquired swap-chain image (loadOp CLEAR = kClearColor,
//     finalLayout PRESENT_SRC_KHR), so no manual back-buffer barriers are needed (D3D12 transitions
//     PRESENT -> RENDER_TARGET -> PRESENT by hand).
//     vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, PresentPipeline())
//     vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, PresentPipelineLayout(), 0,
//                             1, &presentSet, 0, nullptr)            // set 0: SAMPLED_IMAGE + SAMPLER
//     vkCmdDraw(cmd, 3, 1, 0, 0)                                     // SV_VertexID fullscreen triangle
//
//   BARRIER B — texture: SHADER_READ_ONLY_OPTIMAL -> GENERAL
//     Back to the storage-image layout so next frame's dispatch can write it again. Issued after
//     the present draw that sampled it, so GPU execution order is:
//         write (dispatch) -> read (present) -> write (next dispatch).
//     (D3D12: ResourceBarrier PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS.)
//
// Why one texture can be both a storage image and a sampled image: the VkImage is the same GPU
// memory, but the STORAGE_IMAGE descriptor and the SAMPLED_IMAGE descriptor are two different views
// over it, and the image's layout/access state is what says which role it is playing right now.
// Alternating GENERAL <-> SHADER_READ_ONLY_OPTIMAL with a pipeline barrier per frame is Vulkan's
// spelling of "compute writes it, graphics reads it".
//
// Per-frame work: 1 vkCmdDispatch(160, 90, 1) + 1 vkCmdDraw(3, 1, 0, 0). No vertex/index buffers.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "ComputeShaderResources.h"
#include "Log.h"
#include "VkCheck.h"

namespace demo {

class ComputeShaderDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time drives the plasma animation (--freeze-time pins the phase for screenshots).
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

        const VkExtent2D extent = m_context->Extent();

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // ===================================================================
        // PASS 1: compute_plasma.hlsl fills the RGBA8 storage image (layout GENERAL)
        // ===================================================================
        ComputeParams params{};
        params.time = time;
        params.width = static_cast<float>(extent.width);
        params.height = static_cast<float>(extent.height);
        params.padding = 0.0f;

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resources.ComputePipeline());

        // Compute set 0: binding 0 STORAGE_IMAGE (gOutput).
        const VkDescriptorSet computeSet = m_resources.ComputeDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resources.ComputePipelineLayout(),
                                0, 1, &computeSet, 0, nullptr);

        // Push the 16-byte ComputeParams (D3D12: SetComputeRoot32BitConstants(0, 4, &params, 0)).
        vkCmdPushConstants(cmd, m_resources.ComputePipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(params), &params);

        // 8x8 threads/group -> 160 x 90 groups covers 1280x720 exactly (D3D12: Dispatch(160, 90, 1)).
        vkCmdDispatch(cmd, m_resources.DispatchGroupsX(), m_resources.DispatchGroupsY(), 1);

        // Storage-image writes -> sampled-image read: GENERAL -> SHADER_READ_ONLY_OPTIMAL.
        // srcStage COMPUTE_SHADER / SHADER_WRITE waits for the dispatch writes; dstStage
        // FRAGMENT_SHADER / SHADER_READ makes them visible to the present pass's texture sampling.
        m_resources.RecordTextureBarrier(cmd,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // ===================================================================
        // PASS 2: present the same texture to the back buffer
        // (unmodified render_to_texture_present.hlsl: SV_VertexID fullscreen triangle + POINT/CLAMP)
        // ===================================================================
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

        // Present set 0: binding 0 SAMPLED_IMAGE (the same texture, sampled view), binding 1 SAMPLER.
        const VkDescriptorSet presentSet = m_resources.PresentDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipelineLayout(),
                                0, 1, &presentSet, 0, nullptr);

        // No vertex or index buffer: VSMain builds the fullscreen triangle from gl_VertexIndex 0..2
        // (D3D12: DrawInstanced(3, 1, 0, 0)).
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        // Texture back to GENERAL so next frame's dispatch can write it again
        // (D3D12: ResourceBarrier PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS).
        m_resources.RecordTextureBarrier(cmd,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)
    ComputeShaderResources m_resources;
};

} // namespace demo