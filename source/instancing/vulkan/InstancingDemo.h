// ---------------------------------------------------------------------------
// [实例化] Vulkan 示例 —— 逐帧录制
//
// InstancingResources.h 一次性创建所有内容（render pass、深度目标、swap chain 视图、
// framebuffer、8 顶点立方体、36 索引缓冲以及由固定种子 xorshift32 生成的 125 条实例缓冲）；
// 本文件只做很少的逐帧工作：
//   * 构造一个 128 字节 SceneConstants 块：固定的 viewProj + fieldRotation = RotateY(time * 0.25)。
//     125 个实例矩阵在 Init 后不再重新计算或上传。
//   * 录制恰好一次索引实例化绘制：
//       vkCmdDrawIndexed(cmd, 36, 125, 0, 0, 0)  -> 每帧绘制调用数：1
//     输入装配器为 36 个索引 x 125 个实例运行顶点着色器，每个实例推进实例缓冲一次
//     （binding 1，VK_VERTEX_INPUT_RATE_INSTANCE）。
//
// 逐帧绑定顺序（Vulkan <-> D3D12）：
//   vkBeginCommandBuffer + vkCmdBeginRenderPass           <-> ResourceBarrier PRESENT->RT，
//                                                              OMSetRenderTargets、Clear*、RSSet*
//   vkCmdBindPipeline                                     <-> SetGraphicsRootSignature + SetPipelineState
//   vkCmdPushConstants(128 字节, VERTEX, 偏移 0)          <-> SetGraphicsRoot32BitConstants(0, 32, &scene, 0)
//   vkCmdBindVertexBuffers(0, 2, {vb, instances}, {0, 0}) <-> IASetVertexBuffers(0, 2, vertexBuffers)
//   vkCmdBindIndexBuffer                                  <-> IASetIndexBuffer + IASetPrimitiveTopology
//   vkCmdDrawIndexed(36, 125, 0, 0, 0)                    <-> DrawIndexedInstanced(36, 125, 0, 0, 0)
//   vkCmdEndRenderPass + vkEndCommandBuffer + EndFrame    <-> ResourceBarrier RT->PRESENT、Close、EndFrame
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
        // viewProj 整个运行期间固定不变；只有 fieldRotation 每帧变化。
        const VkExtent2D extent = context.Extent();
        m_scene = InstancingResources::MakeBaseSceneConstants(extent.width, extent.height);
    }

    // info.time 驱动整个立方体场的旋转（--freeze-time 可固定它以便复现截图）。
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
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

        // 场景的每帧 CPU 工作：128 字节常量块中的一个 RotateY 矩阵。
        // 125 个实例矩阵在启动时生成一次，之后一直保存在 host-visible 实例缓冲中
        // （每帧逐实例 CPU 开销为零）。
        InstancingResources::SceneConstants scene = m_scene;
        scene.fieldRotation = common::RotateY(time * InstancingResources::kFieldSpinSpeed);

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // 两个清屏值按附件顺序排列：[0] = 颜色，[1] = 深度（1.0 = 最远，即「空」）。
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

        // 推入本帧的 128 字节常量（D3D12：SetGraphicsRoot32BitConstants(0, 32, &scene, 0)）。
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(scene), &scene);

        // 一次调用绑定两个顶点缓冲：binding 0 = 8 个立方体角点（逐顶点），binding 1 =
        // 125 个实例（逐实例，管线中 binding 1 的 VK_VERTEX_INPUT_RATE_INSTANCE）。
        const VkBuffer vertexBuffers[2] = {m_resources.VertexBuffer(), m_resources.InstanceBuffer()};
        const VkDeviceSize vertexOffsets[2] = {0, 0};
        vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, vertexOffsets);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);

        // 本示例的全部要点：所有 125 个立方体只用一次索引实例化绘制。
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