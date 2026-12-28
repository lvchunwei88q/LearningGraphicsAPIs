// ---------------------------------------------------------------------------
// [Compute Shader] Vulkan 示例 —— 逐帧录制（compute pass + present pass）
//
// ComputeShaderResources.h 一次性创建所有内容（R8G8B8A8_UNORM storage/sampled 图像及
// 两个视图、POINT+CLAMP 采样器、compute 和 present 描述符集、compute 管线，以及由未修改的
// render_to_texture_present.hlsl 构建的 present 管线）；本文件录制每一帧的两个 pass：
// this file records the two passes of every frame:
//   PASS 1 —— compute：填充 storage image
//     vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ComputePipeline())
//     vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ComputePipelineLayout(), 0,
//                             1, &computeSet, 0, nullptr)            // set 0 binding 0 STORAGE_IMAGE
//     vkCmdPushConstants(cmd, ComputePipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
//                        sizeof(ComputeParams), &params)             // time, width, height, padding（16 B）
//     vkCmdDispatch(cmd, DispatchGroupsX(), DispatchGroupsY(), 1)   // 1280x720 对应 160 x 90 x 1
//     图像状态：GENERAL -> GENERAL。（D3D12：Dispatch(160, 90, 1)，纹理保持 UNORDERED_ACCESS。）
//     Image state: GENERAL -> GENERAL. (D3D12: Dispatch(160, 90, 1), texture stays UNORDERED_ACCESS.)
//   BARRIER A —— 纹理：GENERAL -> SHADER_READ_ONLY_OPTIMAL
//     pass 2 通过 SAMPLED_IMAGE 描述符采样图像之前必需。compute shader 把它作为
//     storage image 写入；写入（COMPUTE_SHADER 的 SHADER_WRITE）必须对 fragment shader 的
//     采样读取（FRAGMENT_SHADER 的 SHADER_READ）可用/可见，且图像布局必须变为 sampled-image
//     描述符声明的布局（VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL）。省略此屏障是经典的
//     compute -> graphics bug：present pass 采样到过期或只写一半的纹素，validation 报告
//     布局/hazard 不匹配。（D3D12：ResourceBarrier UNORDERED_ACCESS ->
//     PIXEL_SHADER_RESOURCE。）
//     reports a layout/hazard mismatch. (D3D12: ResourceBarrier UNORDERED_ACCESS ->
//   PASS 2 —— present：把同一张纹理画到后台缓冲
//     vkCmdBeginRenderPass(m_context->RenderPass(), m_context->Framebuffer(frame.imageIndex))：
//     VkContext 自带的纯颜色 pass，用于已获取的 swap-chain 图像（loadOp CLEAR = kClearColor，
//     finalLayout PRESENT_SRC_KHR），因此无需手动后台缓冲屏障（D3D12 手动转换
//     PRESENT -> RENDER_TARGET -> PRESENT）。
//     vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, PresentPipeline())
//     vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, PresentPipelineLayout(), 0,
//                             1, &presentSet, 0, nullptr)            // set 0：SAMPLED_IMAGE + SAMPLER
//     vkCmdDraw(cmd, 3, 1, 0, 0)                                     // SV_VertexID 全屏三角形
//                             1, &presentSet, 0, nullptr)            // set 0: SAMPLED_IMAGE + SAMPLER
//   BARRIER B —— 纹理：SHADER_READ_ONLY_OPTIMAL -> GENERAL
//     回到 storage-image 布局，使下一帧 dispatch 可以再次写入。在采样它的 present
//     绘制之后发出，因此 GPU 执行顺序为：
//         写（dispatch）-> 读（present）-> 写（下一帧 dispatch）。
//     （D3D12：ResourceBarrier PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS。）
//         write (dispatch) -> read (present) -> write (next dispatch).
// 为什么一张纹理可以同时是 storage image 和 sampled image：VkImage 是同一块 GPU
// 内存，但 STORAGE_IMAGE 描述符和 SAMPLED_IMAGE 描述符是它上面的两个不同视图，
// 图像的布局/访问状态说明它当前扮演什么角色。每帧用 pipeline barrier 在
// GENERAL <-> SHADER_READ_ONLY_OPTIMAL 之间交替，就是 Vulkan 表达「compute 写、graphics 读」的方式。
// over it, and the image's layout/access state is what says which role it is playing right now.
// 每帧工作：1 次 vkCmdDispatch(160, 90, 1) + 1 次 vkCmdDraw(3, 1, 0, 0)。无顶点/索引缓冲。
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

    // info.time 驱动 plasma 动画（--freeze-time 为截图固定相位）。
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

        const VkExtent2D extent = m_context->Extent();

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // ===================================================================
        // PASS 1：compute_plasma.hlsl 填充 RGBA8 storage image（布局 GENERAL）
        // ===================================================================
        ComputeParams params{};
        params.time = time;
        params.width = static_cast<float>(extent.width);
        params.height = static_cast<float>(extent.height);
        params.padding = 0.0f;

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resources.ComputePipeline());

        // Compute set 0：binding 0 STORAGE_IMAGE（gOutput）。
        const VkDescriptorSet computeSet = m_resources.ComputeDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resources.ComputePipelineLayout(),
                                0, 1, &computeSet, 0, nullptr);

        // 推送 16 字节 ComputeParams（D3D12：SetComputeRoot32BitConstants(0, 4, &params, 0)）。
        vkCmdPushConstants(cmd, m_resources.ComputePipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(params), &params);

        // 8x8 线程/组 -> 160 x 90 组恰好覆盖 1280x720（D3D12：Dispatch(160, 90, 1)）。
        vkCmdDispatch(cmd, m_resources.DispatchGroupsX(), m_resources.DispatchGroupsY(), 1);

        // Storage-image 写入 -> sampled-image 读取：GENERAL -> SHADER_READ_ONLY_OPTIMAL。
        // srcStage COMPUTE_SHADER / SHADER_WRITE 等待 dispatch 写入；dstStage
        // FRAGMENT_SHADER / SHADER_READ 让它们对 present pass 的纹理采样可见。
        m_resources.RecordTextureBarrier(cmd,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // ===================================================================
        // PASS 2：把同一张纹理呈现到后台缓冲
        // （未修改的 render_to_texture_present.hlsl：SV_VertexID 全屏三角形 + POINT/CLAMP）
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

        // Present set 0：binding 0 SAMPLED_IMAGE（同一张纹理的 sampled 视图），binding 1 SAMPLER。
        const VkDescriptorSet presentSet = m_resources.PresentDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipelineLayout(),
                                0, 1, &presentSet, 0, nullptr);

        // 无顶点或索引缓冲：VSMain 用 gl_VertexIndex 0..2 构建全屏三角形
        // （D3D12：DrawInstanced(3, 1, 0, 0)）。
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        // 纹理回到 GENERAL，使下一帧 dispatch 可以再次写入
        // （D3D12：ResourceBarrier PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS）。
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