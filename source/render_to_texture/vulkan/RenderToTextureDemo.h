// ---------------------------------------------------------------------------
// [Render To Texture] Vulkan 示例 —— 逐帧录制（两个 pass）
//
// RenderToTextureResources.h 一次性创建所有内容（离屏 render pass + 颜色/深度图像、
// 附件/采样视图、framebuffer、立方体缓冲、POINT+CLAMP 采样器、描述符 set 0 以及
// 两个管线）；本文件录制每一帧的两个 pass：
//
//   PASS 1 —— 场景 -> 离屏纹理
//     vkCmdBeginRenderPass(m_offscreenRenderPass, {附件视图, 深度视图})，颜色清为
//     kClearColor、深度清为 1.0，绑定场景管线，推送与 depth_test 相同的 64 字节 mvp
//     （Transform.mvp，VERTEX，偏移 0），绑定顶点缓冲 0 + uint16 索引缓冲，然后
//     vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)。
//     屏障：离屏颜色 COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL。
//
//   PASS 2 —— 离屏纹理 -> 后台缓冲
//     vkCmdBeginRenderPass(VkContext 的 render pass, VkContext 的 framebuffer(imageIndex))：
//     颜色格式 = swap chain 格式，loadOp CLEAR 且清屏值 kClearColor（与 D3D12 在后台缓冲上
//     的清屏相同；全屏三角形反正会覆盖每个像素），finalLayout PRESENT_SRC_KHR。绑定
//     present 管线，绑定描述符 set 0（采样图像 + 采样器），然后 vkCmdDraw(cmd, 3, 1, 0, 0)
//     ——没有顶点缓冲，VSMain 用 gl_VertexIndex（SV_VertexID）构建三角形。
//     屏障：离屏颜色 SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL（为下一帧
//     pass 1 做准备）。
//
// 每个屏障存在的原因：
//   离屏颜色图像在同一帧的 pass 1 中作为渲染目标附件，在 pass 2 中作为采样图像使用。
//   与 D3D12 不同，Vulkan 的 render pass 只为自己的附件执行布局转换（initialLayout ->
//   subpass 布局 -> finalLayout），而采样图像不是 present pass 的附件，因此
//   「作为附件写入」与「被采样器读取」之间的两次转换必须使用显式 VkImageMemoryBarrier：
//     * pass 1 之后：oldLayout COLOR_ATTACHMENT_OPTIMAL -> newLayout SHADER_READ_ONLY_OPTIMAL，
//       srcStage COLOR_ATTACHMENT_OUTPUT / srcAccess COLOR_ATTACHMENT_WRITE ->
//       dstStage FRAGMENT_SHADER / dstAccess SHADER_READ。布局匹配描述符的
//       imageLayout 字段，访问掩码让附件写入对采样可见。
//     * pass 2 之后：oldLayout SHADER_READ_ONLY_OPTIMAL -> newLayout COLOR_ATTACHMENT_OPTIMAL，
//       srcStage FRAGMENT_SHADER / srcAccess SHADER_READ ->
//       dstStage COLOR_ATTACHMENT_OUTPUT / dstAccess COLOR_ATTACHMENT_WRITE。这是写后读
//       顺序：下一帧场景 pass 只能在本帧采样完成后覆盖该图像。它也恢复离屏 render pass
//       的 initialLayout（COLOR_ATTACHMENT_OPTIMAL）所期望的布局。
//   后台缓冲无需手动屏障：VkContext 的 render pass 自行处理 PRESENT_SRC_KHR <->
//   颜色附件布局（D3D12 则手动转换 PRESENT <-> RENDER_TARGET）。
//   离屏深度图像只在 pass 1 内作为深度附件（initialLayout UNDEFINED，loadOp CLEAR，
//   storeOp DONT_CARE），因此不需要逐帧屏障——与 depth_test 的深度缓冲完全相同。
//
// 每帧绘制调用：2 次（立方体一次 vkCmdDrawIndexed，全屏 present 三角形一次 vkCmdDraw）。
// ---------------------------------------------------------------------------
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

    // info.time 像 depth_test 一样驱动立方体旋转（--freeze-time 可固定它）。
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

        // 与 D3D12 孪生实现（及 depth_test）相同的相机 / 动画 / MVP 组装，结合顺序也相同，
        // 因此冻结截图显示相同的立方体姿态，连上传矩阵的位级都一致：
        //   world = RotateY(time * 0.8) * RotateX(time * 0.48),  view = LookAt(...),  mvp = P * (V * W)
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
        // PASS 1：把立方体画进离屏 RGBA8 图像（+ 离屏 D32 深度）
        // ===================================================================
        // 两个清屏值按离屏 render pass 的附件顺序排列：[0] 颜色，[1] 深度。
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

        // 推送本帧的 mvp（D3D12：SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)）。
        vkCmdPushConstants(cmd, m_resources.ScenePipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(transform), &transform);

        // Binding 0 = 8 顶点立方体（VertexPC，管线顶点输入中步长 24）。
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);

        // 36 个索引 -> 一个立方体的 12 个三角形（D3D12：DrawIndexedInstanced(36, 1, 0, 0, 0)）。
        vkCmdDrawIndexed(cmd, RenderToTextureResources::kCubeIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // 离屏图像刚作为颜色附件写入；pass 2 会采样它，因此
        // 转换 COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL（D3D12：
        // RENDER_TARGET -> PIXEL_SHADER_RESOURCE）。
        m_resources.RecordOffscreenBarrier(cmd,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // ===================================================================
        // PASS 2：把离屏纹理呈现到后台缓冲
        // ===================================================================
        // VkContext 自带的 render pass + 针对已获取 swap chain 图像的 framebuffer：纯颜色，
        // loadOp CLEAR（清屏值 kClearColor，与 D3D12 的 ClearRenderTargetView 相同），finalLayout
        // PRESENT_SRC_KHR。后台缓冲的布局转换属于该 render pass 的一部分。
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

        // 描述符 set 0 = { binding 0：离屏采样图像，binding 1：采样器 }。
        // 该 set 只在 Init 中写入一次；绑定状态属于命令缓冲，因此每帧都要重新绑定
        // （D3D12 出于同样原因每帧绑定其 SRV 描述符表）。
        const VkDescriptorSet presentSet = m_resources.PresentDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_resources.PresentPipelineLayout(), 0, 1, &presentSet, 0, nullptr);

        // 不绑定顶点或索引缓冲：VSMain 把 gl_VertexIndex 0..2 变成全屏三角形
        // （D3D12：空输入布局下的 DrawInstanced(3, 1, 0, 0)）。
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        // 离屏图像回到 COLOR_ATTACHMENT_OPTIMAL，使下一帧 pass 1 可以再次写入。
        // 该操作在采样它的 present 绘制之后发出，顺序为：
        // 写（pass 1）-> 读（pass 2）-> 写（下一帧）。D3D12：
        // PIXEL_SHADER_RESOURCE -> RENDER_TARGET。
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