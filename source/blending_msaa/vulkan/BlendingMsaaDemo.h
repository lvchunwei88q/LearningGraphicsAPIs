// ---------------------------------------------------------------------------
// [Blending + MSAA] Vulkan 示例 —— 逐帧录制
//
// BlendingMsaaResources.h 一次性创建所有内容（4x MSAA 颜色 + 深度目标、单采样
// resolved 图像、离屏 render pass + framebuffer、立方体/四边形缓冲、POINT 采样器 + present
// 描述符集、不透明 + 透明 MSAA 管线、全屏 present 管线）。本文件录制一帧：
// records one frame:
//   PASS 1 —— 不透明 + 透明几何进入 4x MSAA render pass
//     vkCmdBeginRenderPass(renderPass = m_resources.RenderPass(), framebuffer = offscreen,
//                          clear color = common::kClearColor, clear depth = 1.0)
//       绑定不透明管线，推送 mvpCube（64 B，VERTEX），绑定立方体 VB + uint16 IB，
//            vkCmdDrawIndexed(36, 1, 0, 0, 0)          -> 12 个三角形，缩放到 0.9 的 depth_test 立方体
//       绑定透明管线，推送 mvpQuads，绑定四边形 VB（无索引缓冲），
//            vkCmdDraw(30, 1, 0, 0)                    -> 5 个四边形 * 2 个三角形，远 -> 近
//     vkCmdEndRenderPass
//     vkCmdEndRenderPass
//   RESOLVE + PRESENT —— 4x MSAA 颜色 -> resolved 图像 -> swap chain
//     BARRIER 1：MSAA 颜色     COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL   (D3D12: RENDER_TARGET  -> RESOLVE_SOURCE)
//     vkCmdResolveImage(MSAA 颜色 -> resolved 单采样 RGBA8 图像)                  (D3D12: ResolveSubresource)
//     BARRIER 2：resolved 图像 TRANSFER_DST_OPTIMAL     -> SHADER_READ_ONLY_OPTIMAL（present pass 读取）
//     BARRIER 3：MSAA 颜色     TRANSFER_SRC_OPTIMAL     -> COLOR_ATTACHMENT_OPTIMAL (D3D12: RESOLVE_SOURCE -> RENDER_TARGET)
//     present pass：vk::Context 的 swap-chain render pass + 全屏 present 管线以 POINT + CLAMP
//                   采样 resolved 图像，vkCmdDraw(3, 1, 0, 0)
//     BARRIER 4：resolved 图像 SHADER_READ_ONLY_OPTIMAL -> TRANSFER_DST_OPTIMAL（下一帧 resolve 目标）
//     vkEndCommandBuffer -> m_context->EndFrame(frame)（提交 + present + 可选 --screenshot 拷贝）
//     vkEndCommandBuffer -> m_context->EndFrame(frame) (submit + present + optional --screenshot copy)
// 为什么每个屏障都需要（D3D12 孪生实现在 source/blending_msaa/d3d12/BlendingMsaaDemo.h）：
//   * BARRIER 1：render pass 让 4x 颜色图像留在 COLOR_ATTACHMENT_OPTIMAL；vkCmdResolveImage
//     把它作为 transfer 源读取（规范：srcImageLayout 必须是 TRANSFER_SRC_OPTIMAL 或 GENERAL），
//     且其 COLOR_ATTACHMENT_WRITE 写入必须对 TRANSFER 读取可见。
//   * BARRIER 2：resolve 把单采样图像作为 TRANSFER_DST 写入；present pass 的 fragment shader
//     采样它，因此必须转到 SHADER_READ_ONLY_OPTIMAL（描述符集声明的布局），
//     且 TRANSFER_WRITE 必须对 SHADER_READ 可见。
//   * BARRIER 3：下一帧 render pass 声明 MSAA 颜色的 initialLayout 为
//     COLOR_ATTACHMENT_OPTIMAL，因此图像从 TRANSFER_SRC_OPTIMAL 返回（D3D12 屏障 4）。
//   * BARRIER 4：下一帧 vkCmdResolveImage 把 resolved 图像作为 TRANSFER_DST 写入，因此它
//     从 SHADER_READ_ONLY_OPTIMAL 回到 TRANSFER_DST_OPTIMAL（「返回初始状态」屏障，
//     对应 D3D12 为 MSAA 颜色设置的第 4 个屏障）。
//   深度无需屏障：留在 render pass 内（loadOp CLEAR，storeOp DONT_CARE）。
//   swap-chain 图像无需手动屏障：vk::Context 的 render pass 依次转换
//   UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL -> PRESENT_SRC_KHR。
//   UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL -> PRESENT_SRC_KHR.
// 关于 D3D12 孪生实现的四个屏障：D3D12 直接解析到 swap-chain 后台缓冲
// （PRESENT -> RESOLVE_DEST -> PRESENT），因此其后台缓冲屏障 2、3 在 Vulkan 没有对应物
// （swap chain 图像只被 present pass 作为 COLOR_ATTACHMENT 触碰）。Vulkan 额外的一步是
// 单采样中间图像和把它 1:1 拷贝到 swap chain 的全屏 POINT present——原因见
// BlendingMsaaResources.h 顶部长注释。
// onto the swap chain — see the long comment at the top of BlendingMsaaResources.h for why.
// 每帧工作：1 次索引绘制（36 索引）+ 1 次非索引绘制（30 顶点）+ 1 次 resolve + 1 个全屏三角形。
// ---------------------------------------------------------------------------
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

    // info.time 驱动不透明立方体旋转（--freeze-time 为截图固定相位）。
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；释放 demo 自己的 GPU 资源。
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

        // 每帧矩阵——与 D3D12 孪生实现相同的表达式和顺序，因此浮点数值逐位一致。
        // 立方体绕 Y 旋转并绕 X 倾斜；四边形是静态世界空间 billboard，由 P*V 观察。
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
        // PASS 1：4x MSAA render pass——清屏颜色 + 深度，绘制不透明立方体和透明四边形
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
        // 两个附件的 loadOp CLEAR 等价于 D3D12 的 ClearRenderTargetView + ClearDepthStencilView；
        // 视口/剪刀是烘焙进管线的静态状态。
        vkCmdBeginRenderPass(cmd, &msaaPass, VK_SUBPASS_CONTENTS_INLINE);

        const VkDeviceSize vbOffset = 0;

        // -------- PASS 1：不透明立方体（关闭混合，深度 LESS + write ON，剔除 BACK）--------
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.OpaquePipeline());
        // b0 mvp：D3D12 SetGraphicsRoot32BitConstants(0, 16, &mvpCube, 0) <-> push constants（64 B，VERTEX）
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(TransformData), &mvpCube);
        const VkBuffer cubeVb = m_resources.CubeVertexBuffer();
        vkCmdBindVertexBuffers(cmd, 0, 1, &cubeVb, &vbOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.CubeIndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, BlendingMsaaResources::kCubeIndexCount, 1, 0, 0, 0);

        // -------- PASS 2：透明四边形（混合 SRC_ALPHA/INV_SRC_ALPHA + ADD，深度 LESS + write OFF，剔除 NONE）--------
        // 只切换管线就改变固定功能状态：着色器对、VertexPCA 输入和
        // push constant 块保持不变。四边形在世界空间，所以 mvp = P*V。
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.TransparentPipeline());
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(TransformData), &mvpQuads);
        const VkBuffer quadVb = m_resources.QuadVertexBuffer();
        vkCmdBindVertexBuffers(cmd, 0, 1, &quadVb, &vbOffset);
        // 无索引缓冲：30 个顶点 = 5 个四边形 * 2 个三角形，按远 -> 近存储并绘制。
        vkCmdDraw(cmd, BlendingMsaaResources::kQuadVertexCount, 1, 0, 0);

        vkCmdEndRenderPass(cmd);

        // ===================================================================
        // 解析 4x MSAA 颜色 -> 单采样 resolved 图像，再呈现到 swap chain
        // ===================================================================

        // BARRIER 1：MSAA 颜色离开 render-pass 布局，成为 resolve 源。
        // （D3D12 BARRIER 1：MSAA 颜色纹理上 RENDER_TARGET -> RESOLVE_SOURCE。）
        m_resources.RecordMsaaColorBarrier(cmd,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

        // vkCmdResolveImage 把每个像素的 4 个采样平均到单采样图像。
        // 布局必须是 TRANSFER_SRC_OPTIMAL（源）/ TRANSFER_DST_OPTIMAL（目标）；两个子资源
        // 均为颜色 aspect、mip 0、layer 0、layerCount 1、全尺寸。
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

        // BARRIER 2：resolved 图像成为 present pass 的采样图像（描述符集写入时的布局），
        // 且 resolve 写入对 shader 可见。
        m_resources.RecordResolvedBarrier(cmd,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // BARRIER 3：MSAA 颜色回到附件布局，供下一帧 render pass 使用。
        // （D3D12 BARRIER 4：RESOLVE_SOURCE -> RENDER_TARGET。）
        m_resources.RecordMsaaColorBarrier(cmd,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

        // PRESENT pass：vk::Context 自带的 render pass 写入 swap-chain 图像（单采样）。
        // 其 loadOp CLEAR 使用 kClearColor；随后全屏三角形覆盖每个像素。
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

        // BARRIER 4：resolved 图像回到 resolve 目标布局，供下一帧使用。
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