// ---------------------------------------------------------------------------
// [Resource States] Vulkan 示例 —— 逐帧录制完整的布局循环
//
// 一张离屏 R8G8B8A8_UNORM 图像（「offscreen」）每帧走这条完全固定的序列，
// 每次迁移都记为
//   [STATE] offscreen: <from> -> <to>
// （每帧五行，顺序严格如下 —— 形式与 D3D12 相同，只是用 Vulkan 布局名
//  取代 D3D12_RESOURCE_STATES 名称）：
//
//   1. COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//        （D3D12: RENDER_TARGET -> PIXEL_SHADER_RESOURCE）
//        pass 1 把 depth_test 的旋转立方体渲染到 offscreen（带 D32_SFLOAT 深度
//        附件）。Display pass 1 把 offscreen 作为采样图像绑定（set 0 binding 0，t0），
//        并把取反的颜色（1 - rgb）写到后备缓冲。
//   2. SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL
//        （D3D12: PIXEL_SHADER_RESOURCE -> COPY_SOURCE）
//        用 vkCmdCopyImage 把 offscreen -> copyTarget。copyTarget 永远保持 TRANSFER_DST_OPTIMAL
//        （从不被渲染或采样），所以不需要逐帧迁移。
//   3. TRANSFER_SRC_OPTIMAL -> GENERAL
//        （D3D12: COPY_SOURCE -> UNORDERED_ACCESS）
//        计算着色器通过 u0 原地给 offscreen 上色（存储图像，set 0 binding 0）：
//        rgb = rgb * 0.8 + (0.10, 0.04, 0.0)。Vulkan 用 VK_IMAGE_LAYOUT_GENERAL 作为存储
//        图像的布局（D3D12：UNORDERED_ACCESS 状态）。
//   4. GENERAL -> SHADER_READ_ONLY_OPTIMAL
//        （D3D12: UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE）
//        最终显示再次采样 offscreen（同一 display pipeline）并覆盖后备
//        缓冲；因此抓取的冻结帧显示的是计算上色后的结果。
//   5. SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL
//        （D3D12: PIXEL_SHADER_RESOURCE -> RENDER_TARGET）
//        把 offscreen 送回初始布局，供下一帧的 pass 1 使用。
//
// 后备缓冲由 VkContext 的 render pass 处理（initialLayout UNDEFINED，loadOp CLEAR，
// 帧末 finalLayout PRESENT_SRC_KHR）；D3D12 对称端则显式做
// PRESENT -> RENDER_TARGET -> PRESENT。两者都不计入五行 [STATE] 行。
// 深度全程保持 DEPTH_STENCIL_ATTACHMENT_OPTIMAL（D3D12：DEPTH_WRITE），
// copyTarget 全程保持 TRANSFER_DST_OPTIMAL（D3D12：COPY_DEST）。
//
// 每个 barrier 存在的原因：
//   Vulkan 跟踪图像的布局，每种用法都要求特定布局：颜色附件
//   （COLOR_ATTACHMENT_OPTIMAL）、采样图像（SHADER_READ_ONLY_OPTIMAL）、传输源
//   （TRANSFER_SRC_OPTIMAL）、存储图像（GENERAL）。验证层会报告
//   图像实际布局与描述符/命令所期望布局之间的任何不匹配。末尾的
//   反向迁移闭合整个循环。
//
// 每帧录制：3 次 draw（场景立方体、display 1、最终 display）+ 1 次 vkCmdDispatch(160, 90, 1)
// + 1 次 vkCmdCopyImage + 5 次显式布局迁移（+ dispatch 之后 1 个计算->片元内存屏障，
// 它不改变布局，因此不是 [STATE] 行）。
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
#include "ResourceStatesResources.h"
#include "VkCheck.h"

namespace demo {

class ResourceStatesDemo {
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
    // 在 offscreen 图像上发出一次布局迁移，并按固定格式记录：
    //   [STATE] <resource>: <from> -> <to>
    // 即 ResourceStatesDemo.h 里 D3D12 的 Transition() 辅助函数（日志 + ResourceBarrier）的 Vulkan 对称实现。
    static void Transition(VkCommandBuffer cmd, VkImage image, const char* resourceName,
                           VkImageLayout before, VkImageLayout after,
                           VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                           VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
        LOG_INFO("[STATE] %s: %s -> %s", resourceName,
                 ResourceStatesResources::LayoutName(before),
                 ResourceStatesResources::LayoutName(after));
        ResourceStatesResources::RecordColorTransition(cmd, image, before, after, srcStage, srcAccess,
                                                       dstStage, dstAccess);
    }

    // 显示 pass（「display 1」与最终 display）：全屏三角形通过 display 描述符集
    // 采样 offscreen，并把取反后的 texel 写到后备缓冲。
    // 使用 VkContext 自带的 render pass + framebuffer(imageIndex)（交换链格式，loadOp CLEAR
    // 使用 kClearColor，finalLayout PRESENT_SRC_KHR）。D3D12 对应：DrawDisplay()。
    void DrawDisplay(VkCommandBuffer cmd, const vk::Frame& frame) {
        const VkExtent2D extent = m_context->Extent();
        VkClearValue clear{};
        clear.color.float32[0] = common::kClearColor[0];
        clear.color.float32[1] = common::kClearColor[1];
        clear.color.float32[2] = common::kClearColor[2];
        clear.color.float32[3] = common::kClearColor[3];

        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_context->RenderPass();
        pass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = extent;
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.DisplayPipeline());
        // 描述符集 0 = { binding 0：offscreen 采样视图，binding 1：POINT+CLAMP 采样器 }。
        // 每次 display pass 都重新绑定，因为绑定状态是逐命令缓冲录制的。
        const VkDescriptorSet displaySet = m_resources.DisplayDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                m_resources.DisplayPipelineLayout(), 0, 1, &displaySet, 0, nullptr);
        // 不绑定顶点或索引缓冲：VSMain 把 gl_VertexIndex 0..2 变成全屏
        // 三角形（D3D12：DrawInstanced(3, 1, 0, 0)）。
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
    }

    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链无效，跳过本帧（固定尺寸窗口下不会发生）
        }

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        const VkExtent2D extent = m_context->Extent();
        const VkImage offscreen = m_resources.OffscreenImage();
        const VkImage copyTarget = m_resources.CopyTargetImage();

        // ===================================================================
        // PASS 1：场景 -> 离屏纹理（COLOR_ATTACHMENT_OPTIMAL）+ 深度
        // ===================================================================
        // 与 depth_test（以及 D3D12 对称端）相同的相机 / 动画 / MVP 组装，所以冻结的
        // 立方体姿态在 display 取反与计算上色之前保持一致。
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkClearValue sceneClears[2]{};
        sceneClears[0].color.float32[0] = common::kClearColor[0]; // offscreen 清屏值（kClearColor）
        sceneClears[0].color.float32[1] = common::kClearColor[1];
        sceneClears[0].color.float32[2] = common::kClearColor[2];
        sceneClears[0].color.float32[3] = common::kClearColor[3];
        sceneClears[1].depthStencil.depth = 1.0f;                 // 深度清屏值 1.0
        sceneClears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo scenePass{};
        scenePass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        scenePass.renderPass = m_resources.SceneRenderPass();
        scenePass.framebuffer = m_resources.SceneFramebuffer(); // {offscreen 附件视图, 深度视图}
        scenePass.renderArea.offset = {0, 0};
        scenePass.renderArea.extent = extent;
        scenePass.clearValueCount = 2;
        scenePass.pClearValues = sceneClears;

        vkCmdBeginRenderPass(cmd, &scenePass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.ScenePipeline());
        // 推送本帧的 {mvp}（D3D12：SetGraphicsRoot32BitConstants(0, 16, &transform, 0)）。
        vkCmdPushConstants(cmd, m_resources.ScenePipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0,
                           sizeof(transform), &transform);
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, ResourceStatesResources::kCubeIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // ===================================================================
        // TRANSITION 1：COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL，display pass 1
        // ===================================================================
        // src：场景 pass 写了颜色附件（COLOR_ATTACHMENT_OUTPUT /
        // COLOR_ATTACHMENT_WRITE）。dst：display pass 采样该图像（FRAGMENT_SHADER /
        // SHADER_READ）。描述符的 imageLayout（SHADER_READ_ONLY_OPTIMAL）必须与
        // newLayout 一致，否则验证层报错且采样读到未定义数据。
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        DrawDisplay(cmd, frame);

        // ===================================================================
        // TRANSITION 2：SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL，拷贝到第二张纹理
        // ===================================================================
        // src：display pass 1 采样了该图像（FRAGMENT_SHADER / SHADER_READ）。dst：vkCmdCopyImage
        // 把它作为传输源读取（TRANSFER / TRANSFER_READ）。
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

        VkImageCopy region{};
        region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.srcSubresource.mipLevel = 0;
        region.srcSubresource.baseArrayLayer = 0;
        region.srcSubresource.layerCount = 1;
        region.dstSubresource = region.srcSubresource;
        region.srcOffset = {0, 0, 0};
        region.dstOffset = {0, 0, 0};
        region.extent = {extent.width, extent.height, 1};
        // copyTarget 在 Init 里一次性迁到 TRANSFER_DST_OPTIMAL，之后从不用于其他
        // 用途，所以这里写的布局始终就是它实际所处的布局（D3D12：创建时就在
        // COPY_DEST，从不迁移）。
        vkCmdCopyImage(cmd, offscreen, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       copyTarget, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        // ===================================================================
        // TRANSITION 3：TRANSFER_SRC_OPTIMAL -> GENERAL，计算原地给 offscreen 上色
        // ===================================================================
        // src：拷贝读取了该图像（TRANSFER / TRANSFER_READ）。dst：计算着色器通过
        // 存储图像 u0 读写它（COMPUTE_SHADER / SHADER_READ |
        // SHADER_WRITE），布局为 VK_IMAGE_LAYOUT_GENERAL —— 正是计算描述符的
        // imageLayout 字段所写的布局。
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        const ComputeParams computeParams{extent.width, extent.height};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resources.ComputePipeline());
        // 描述符集 0 = { binding 0：处于 GENERAL 布局的 offscreen 存储视图 }。
        const VkDescriptorSet computeSet = m_resources.ComputeDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                m_resources.ComputePipelineLayout(), 0, 1, &computeSet, 0, nullptr);
        // 推送 {uint width; uint height}（D3D12：SetComputeRoot32BitConstants(0, 2, &params, 0)）。
        vkCmdPushConstants(cmd, m_resources.ComputePipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(computeParams), &computeParams);
        // ceil(width/8) x ceil(height/8) x 1 个 8x8 线程的组：1280x720 -> 160x90x1。
        vkCmdDispatch(cmd, (extent.width + ResourceStatesResources::kThreadGroupSize - 1) /
                               ResourceStatesResources::kThreadGroupSize,
                      (extent.height + ResourceStatesResources::kThreadGroupSize - 1) /
                          ResourceStatesResources::kThreadGroupSize,
                      1);

        // 计算写入 -> 片元读取 的内存屏障（D3D12 UAV barrier 的 Vulkan 对称实现）：
        // 它让存储图像的写入对后续采样图像读取可见。它不
        // 改变布局，所以不是状态迁移，不是 [STATE] 行。
        {
            VkMemoryBarrier memoryBarrier{};
            memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            memoryBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &memoryBarrier, 0,
                                 nullptr, 0, nullptr);
        }

        // ===================================================================
        // TRANSITION 4：GENERAL -> SHADER_READ_ONLY_OPTIMAL，最终显示
        // ===================================================================
        // src：计算着色器写了该图像（COMPUTE_SHADER / SHADER_WRITE）。dst：最终
        // display 采样它（FRAGMENT_SHADER / SHADER_READ）。
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        // 第二次 display pass 覆盖后备缓冲（VkContext 的 render pass 先清屏，再由
        // 全屏三角形覆盖整个视口）；抓取的帧显示上色后的
        // 结果，证明存储图像写入确实发生、且迁移 4 让它可被采样。
        DrawDisplay(cmd, frame);

        // ===================================================================
        // TRANSITION 5：SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL，闭合循环
        // ===================================================================
        // src：最终 display 采样了该图像（FRAGMENT_SHADER / SHADER_READ）。dst：下一帧的
        // 场景 pass 把它作为颜色附件写入（COLOR_ATTACHMENT_OUTPUT /
        // COLOR_ATTACHMENT_WRITE）—— 同时恢复场景 render pass 的 initialLayout。
        Transition(cmd, offscreen, "offscreen",
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // 由 DemoRunner 所有（生命周期长于示例）
    ResourceStatesResources m_resources;
};

} // 命名空间 demo