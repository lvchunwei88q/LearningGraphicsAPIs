// ---------------------------------------------------------------------------
// [Instancing] Vulkan example — per-frame recording
//
// InstancingResources.h creates everything once (render pass, depth target, swap chain views,
// framebuffers, 8-vertex cube, 36-index buffer and the 125-entry instance buffer generated with
// a fixed-seed xorshift32); this file only does the tiny per-frame work:
//   * build ONE 128-byte SceneConstants block: fixed viewProj + fieldRotation = RotateY(time * 0.25).
//     The 125 instance matrices are never recomputed or re-uploaded after Init.
//   * record exactly ONE indexed instanced draw:
//       vkCmdDrawIndexed(cmd, 36, 125, 0, 0, 0)  -> draw calls per frame: 1
//     The input assembler runs the vertex shader for 36 indices x 125 instances while stepping
//     through the instance buffer once per instance (binding 1, VK_VERTEX_INPUT_RATE_INSTANCE).
//
// Per-frame binding order (Vulkan <-> D3D12):
//   vkBeginCommandBuffer + vkCmdBeginRenderPass           <-> ResourceBarrier PRESENT->RT,
//                                                              OMSetRenderTargets, Clear*, RSSet*
//   vkCmdBindPipeline                                     <-> SetGraphicsRootSignature + SetPipelineState
//   vkCmdPushConstants(128 bytes, VERTEX, offset 0)       <-> SetGraphicsRoot32BitConstants(0, 32, &scene, 0)
//   vkCmdBindVertexBuffers(0, 2, {vb, instances}, {0, 0}) <-> IASetVertexBuffers(0, 2, vertexBuffers)
//   vkCmdBindIndexBuffer                                  <-> IASetIndexBuffer + IASetPrimitiveTopology
//   vkCmdDrawIndexed(36, 125, 0, 0, 0)                    <-> DrawIndexedInstanced(36, 125, 0, 0, 0)
//   vkCmdEndRenderPass + vkEndCommandBuffer + EndFrame    <-> ResourceBarrier RT->PRESENT, Close, EndFrame
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <array>
#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "InstancingResources.h"
#include "Log.h"
#include "VkCheck.h"

namespace demo {

class InstancingDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        // viewProj is fixed for the whole run; only fieldRotation changes per frame.
        const VkExtent2D extent = context.Extent();
        m_scene = InstancingResources::MakeBaseSceneConstants(extent.width, extent.height);
    }

    // info.time drives the whole-field spin (--freeze-time pins it for reproducible screenshots).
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

        // Per-frame CPU work for the scene: ONE RotateY matrix in the 128-byte constants block.
        // The 125 instance matrices were generated once at startup and stay untouched in the
        // host-visible instance buffer (zero per-instance CPU cost per frame).
        InstancingResources::SceneConstants scene = m_scene;
        scene.fieldRotation = common::RotateY(time * InstancingResources::kFieldSpinSpeed);

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // Two clear values in attachment order: [0] = color, [1] = depth (1.0 = farthest, "empty").
        VkClearValue clears[2]{};
        clears[0].color.float32[0] = common::kClearColor[0];
        clears[0].color.float32[1] = common::kClearColor[1];
        clears[0].color.float32[2] = common::kClearColor[2];
        clears[0].color.float32[3] = common::kClearColor[3];
        clears[1].depthStencil.depth = 1.0f;
        clears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_resources.RenderPass();
        pass.framebuffer = m_resources.Framebuffer(frame.imageIndex); // {color view, depth view}
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context->Extent();
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.Pipeline());

        // Push this frame's 128-byte constants (D3D12: SetGraphicsRoot32BitConstants(0, 32, &scene, 0)).
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(scene), &scene);

        // Two vertex buffers in ONE call: binding 0 = 8 cube corners (per vertex), binding 1 =
        // 125 instances (per instance, VK_VERTEX_INPUT_RATE_INSTANCE in the pipeline's binding 1).
        const VkBuffer vertexBuffers[2] = {m_resources.VertexBuffer(), m_resources.InstanceBuffer()};
        const VkDeviceSize vertexOffsets[2] = {0, 0};
        vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, vertexOffsets);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);

        // THE whole point of the example: one indexed instanced draw for all 125 cubes.
        // vkCmdDrawIndexed(IndexCount, InstanceCount, FirstIndex, VertexOffset, FirstInstance)
        vkCmdDrawIndexed(cmd, InstancingResources::kCubeIndexCount, InstancingResources::kInstanceCount,
                         0, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)
    InstancingResources m_resources;
    InstancingResources::SceneConstants m_scene{};
};

} // namespace demo