// ---------------------------------------------------------------------------
// [Deferred MRT] Vulkan 示例 —— 逐帧录制（两个 pass）
//
// DeferredMrtResources.h 一次性创建全部内容（带两个颜色附件加深度的 G-buffer render pass、
// albedo/normal/depth 图像及其 attachment + sampled 视图、framebuffer、立方体
// 缓冲、POINT+CLAMP 采样器、光照描述符集 0 和两个 pipeline）；本文件
// 录制每一帧的两个 pass：
//
//   PASS 1 —— G-buffer（立方体 -> albedo SV_Target0 + normal SV_Target1 + 深度）
//     vkCmdBeginRenderPass(m_gbufferRenderPass, {albedo 视图, normal 视图, depth 视图})，CLEAR
//     albedo 为 kAlbedoClear、normal 为 kNormalClear、深度为 1.0，绑定 G-buffer pipeline，
//     推送与 D3D12 对称端相同的 128 字节 {mvp, world}（Frame，VERTEX | FRAGMENT，偏移 0），
//     绑定顶点缓冲 0 + uint16 索引缓冲，然后 vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)。
//     Barrier：albedo + normal 从 COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL，
//               深度从 DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL。
//
//   PASS 2 —— 光照（全屏三角形读 G-buffer + 深度 -> 后备缓冲）
//     vkCmdBeginRenderPass(VkContext 的 render pass，VkContext 的 framebuffer(imageIndex))：
//     颜色格式 = 交换链格式，loadOp CLEAR 使用 kClearColor，finalLayout PRESENT_SRC_KHR。
//     绑定光照 pipeline，绑定描述符集 0（albedo、normal、depth + 采样器），然后
//     vkCmdDraw(cmd, 3, 1, 0, 0) —— 无顶点缓冲，VSMain 由 gl_VertexIndex 构造三角形。
//     屏幕左半边显示由 albedo+normal 得到的 N.L 光照；右半边把作为 gDepth（t2）
//     采样的线性化深度可视化。
//     Barrier：albedo + normal 从 SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL，
//               深度从 SHADER_READ_ONLY_OPTIMAL -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL（为
//               下一帧的 G-buffer pass 就绪）。
//
// 每个 barrier 存在的原因：
//   G-buffer 图像在**同一帧**的 pass 1 里是渲染目标、pass 2 里是采样图像。Vulkan 的 render pass
//   只对自己的附件做布局迁移，而这些采样图像并不是光照 pass 的附件
//   （VkContext 的 render pass 只有一个交换链颜色附件），所以「作为附件被写」与「被采样器读」
//   之间的每次迁移都必须是显式的 VkImageMemoryBarrier：
//     * pass 1 之后，颜色：oldLayout COLOR_ATTACHMENT_OPTIMAL -> newLayout SHADER_READ_ONLY_OPTIMAL，
//       srcStage COLOR_ATTACHMENT_OUTPUT / srcAccess COLOR_ATTACHMENT_WRITE ->
//       dstStage FRAGMENT_SHADER / dstAccess SHADER_READ。布局与描述符的
//       imageLayout 字段一致，access mask 让附件写入对采样可见。
//     * pass 1 之后，深度：oldLayout DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> newLayout
//       SHADER_READ_ONLY_OPTIMAL，srcStage LATE_FRAGMENT_TESTS / srcAccess
//       DEPTH_STENCIL_ATTACHMENT_WRITE -> dstStage FRAGMENT_SHADER / dstAccess SHADER_READ。
//       深度在片元测试阶段（LATE_FRAGMENT_TESTS）写入，与颜色附件写入
//       （COLOR_ATTACHMENT_OUTPUT）不同 —— D3D12 把这一切藏在 DEPTH_WRITE 后面。
//     * pass 2 之后，颜色：写后读的排序（下一帧的 pass 1 要等本帧采样结束后
//       才能覆盖），oldLayout SHADER_READ_ONLY_OPTIMAL -> newLayout
//       COLOR_ATTACHMENT_OPTIMAL，srcStage FRAGMENT_SHADER / srcAccess SHADER_READ ->
//       dstStage COLOR_ATTACHMENT_OUTPUT / dstAccess COLOR_ATTACHMENT_WRITE。同时恢复
//       G-buffer render pass 的 initialLayout（COLOR_ATTACHMENT_OPTIMAL）所要求的布局。
//     * pass 2 之后，深度：oldLayout SHADER_READ_ONLY_OPTIMAL -> newLayout
//       DEPTH_STENCIL_ATTACHMENT_OPTIMAL，srcStage FRAGMENT_SHADER / srcAccess SHADER_READ ->
//       dstStage EARLY_FRAGMENT_TESTS | LATE_FRAGMENT_TESTS / dstAccess
//       DEPTH_STENCIL_ATTACHMENT_READ | DEPTH_STENCIL_ATTACHMENT_WRITE（pass 1 里深度测试读、
//       深度写入掩码写）。
//   后备缓冲无需手动 barrier：VkContext 的 render pass 自己处理 PRESENT_SRC_KHR <->
//   颜色附件布局（D3D12 则手动切 PRESENT <-> RENDER_TARGET）。
//
// 每帧 draw call 数：2（G-buffer pass 一次 vkCmdDrawIndexed 画立方体，一次 vkCmdDraw
// 画全屏光照三角形）。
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

    // info.time 驱动立方体旋转，与 depth_test 完全相同（--freeze-time 固定它）。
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
            return; // 交换链无效，跳过本帧（固定尺寸窗口下不会发生）
        }

        // 与 D3D12 对称端（以及 depth_test）相同的相机 / 动画 / MVP 组装，且结合顺序相同，
        // 使冻结截图显示相同的立方体姿态，连上传矩阵的
        // 比特都一致：
        //   world = RotateY(time * 0.8) * RotateX(time * 0.48),  view = LookAt(...),  mvp = P * (V * W)
        // world 也会推送给 PSMain，用它旋转重建出的立方体面法线。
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
        // PASS 1：把立方体画进 G-buffer（albedo + normal MRT + D32 深度）
        // ===================================================================
        // G-buffer render pass 附件顺序对应的三个清屏值：[0] albedo，
        // [1] normal，[2] depth。与 D3D12 对称端清屏的值相同。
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
        gbufferPass.framebuffer = m_resources.GbufferFramebuffer(); // {albedo 视图, normal 视图, depth 视图}
        gbufferPass.renderArea.offset = {0, 0};
        gbufferPass.renderArea.extent = extent;
        gbufferPass.clearValueCount = 3;
        gbufferPass.pClearValues = gbufferClears;

        vkCmdBeginRenderPass(cmd, &gbufferPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.GbufferPipeline());

        // 推送本帧的 {mvp, world}（D3D12：SetGraphicsRoot32BitConstants(0, 32, &frame, 0)）。
        // push constant 范围覆盖 VERTEX | FRAGMENT，因为两个阶段都读 b0。
        vkCmdPushConstants(cmd, m_resources.GbufferPipelineLayout(),
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(frameData), &frameData);

        // binding 0 = 8 顶点立方体（VertexPC，pipeline 顶点输入里步长 24）。
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);

        // 36 个索引 -> 一个立方体的 12 个三角形（D3D12：DrawIndexedInstanced(36, 1, 0, 0, 0)）。
        // 像素着色器写 SV_Target0 = albedo 和 SV_Target1 = 编码后的世界法线。
        vkCmdDrawIndexed(cmd, DeferredMrtResources::kCubeIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // G-buffer 图像刚作为附件被写入；pass 2 要采样它们，所以把三者都迁到
        // SHADER_READ_ONLY_OPTIMAL（D3D12：albedo + normal 从 RENDER_TARGET -> PIXEL_SHADER_RESOURCE，
        // depth 从 DEPTH_WRITE -> PIXEL_SHADER_RESOURCE）。
        const VkImage gbufferColorImages[DeferredMrtResources::kGbufferTargetCount] = {
            m_resources.GbufferColorImage(0), // albedo（反照率）
            m_resources.GbufferColorImage(1), // normal（法线）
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
        // PASS 2：光照 —— 全屏三角形读 G-buffer + 深度 -> 后备缓冲
        // ===================================================================
        // VkContext 自带的 render pass + 当前获取的交换链图像对应的 framebuffer：仅颜色附件，
        // loadOp CLEAR（清屏值 kClearColor，与 D3D12 的 ClearRenderTargetView 相同），finalLayout
        // PRESENT_SRC_KHR。后备缓冲的布局迁移由这个 render pass 完成。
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

        // 描述符集 0 = { binding 0：albedo 采样图像，binding 1：normal 采样图像，
        // binding 2：depth 采样图像，binding 3：采样器 }。
        // 该集合在 Init 里写入一次；绑定状态是逐命令缓冲的，所以每帧都要重新绑定
        // （D3D12 每帧绑定 SRV 描述符表也是同样的原因）。
        const VkDescriptorSet lightingSet = m_resources.LightingDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_resources.LightingPipelineLayout(), 0, 1, &lightingSet, 0, nullptr);

        // 不绑定顶点或索引缓冲：VSMain 把 gl_VertexIndex 0..2 变成全屏
        // 三角形（D3D12：空输入布局下 DrawInstanced(3, 1, 0, 0)）。
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        // 把 G-buffer 图像放回各自的附件布局，让下一帧的 pass 1
        // 能再次画进去。在采样它们的 draw 之后提交，顺序是：
        // 写（pass 1）-> 读（pass 2）-> 写（下一帧）。D3D12：
        // PIXEL_SHADER_RESOURCE -> RENDER_TARGET（albedo/normal）以及 -> DEPTH_WRITE（depth）。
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

    vk::Context* m_context = nullptr; // 由 DemoRunner 所有（生命周期长于示例）
    DeferredMrtResources m_resources;
};

} // 命名空间 demo