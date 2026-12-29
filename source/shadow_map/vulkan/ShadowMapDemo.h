// ---------------------------------------------------------------------------
// [阴影贴图] Vulkan 示例 —— 每帧录制（两个 pass，每个 pass 4 次 draw）
//
// ShadowMapResources.h 一次性创建所有对象（阴影贴图 + 视图 + render pass、场景深度、
// 几何、比较采样器 + 描述符 set、pipeline layout + 阴影/主 pipeline）；本文件录制一帧：
//
//   PASS 1 —— 阴影 pass：从光源渲染场景深度到 1024x1024 阴影贴图
//     barrier  ：阴影贴图 -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL（第 1 帧来自 UNDEFINED，
//                之后每帧来自 SHADER_READ_ONLY_OPTIMAL）
//     开始 render pass（shadowRenderPass，清深度 1.0，无颜色附件），viewport 1024x1024
//     绑定阴影 pipeline + 顶点/索引缓冲，每个物体推送 b0 {viewProj, lightViewProj, world}
//     对每个物体：vkCmdDrawIndexed(indexCount, 1, firstIndex, 0, 0)
//     结束 render pass
//     barrier  ：阴影贴图 DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//                （主 pass 通过 set 0 采样它）
//
//   PASS 2 —— 主 pass：相机视角，阴影贴图用 3x3 PCF 采样
//     开始 render pass（mainRenderPass，清颜色 + 深度 1.0，交换链颜色 + 场景深度）
//     绑定主 pipeline + 描述符 set 0（阴影贴图 sampled image + 比较采样器）
//     绑定顶点/索引缓冲，每个物体推送 b0
//     对每个物体：vkCmdDrawIndexed(indexCount, 1, firstIndex, 0, 0)
//     结束 render pass
//
// 合计：每帧 8 次索引绘制（4 阴影 + 4 主 pass）；第 1 帧之后每帧两次阴影贴图布局切换
// （写 -> 读、读 -> 写），次数与 D3D12 孪生实现相同。
// 两个 pass 绑定相同的顶点/索引缓冲和相同的每物体常量，所以阴影贴图里存的深度
// 就是相机看到的东西的深度。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "Log.h"
#include "VkCheck.h"
#include "VkContext.h"
#include "ShadowMapResources.h"

namespace demo {

class ShadowMapDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        m_lightViewProj = LightViewProjection(); // 整个运行期不变：光源参数从不移动
    }

    // 与 depth_test 一样，info.time 驱动立方体旋转（--freeze-time 可固定它）。
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // DemoRunner 在 WaitIdle() 之后调用；这里只释放 demo 自己创建的资源。
    void Shutdown(vk::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链无效，跳过这一帧（固定尺寸窗口下不会发生）
        }

        // ---- 每个物体的 world 矩阵（与 D3D12 孪生实现完全一致） ----
        //   0 ground        : 单位矩阵（顶点本身就在世界空间）
        //   1 rotating cube : Translate(0, 1, 0) * RotateY(time * 0.8)  -> 在地面上方绕 Y 轴旋转
        //   2 pillar        : Translate(-2.4, 1.5, 0.4)
        //   3 low box       : Translate(2.4, 0.6, -1.4)
        const float angle = time * 0.8f;
        const common::float4x4 worlds[4] = {
            common::Identity(),
            common::Multiply(Translation(0.0f, 1.0f, 0.0f), common::RotateY(angle)),
            Translation(-2.4f, 1.5f, 0.4f),
            Translation(2.4f, 0.6f, -1.4f),
        };

        // ---- 相机（与 D3D12 孪生实现完全一致）：位于场景右上方一点 ----
        const common::float4x4 view = common::LookAt(
            {4.5f, 4.5f, 6.5f}, {0.0f, 0.8f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 viewProj = common::Multiply(projection, view);

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        const ShadowSceneData& scene = m_resources.Scene();
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkDeviceSize vertexOffset = 0;

        // ===================================================================
        // PASS 1 —— 阴影 pass：从光源把深度渲染进阴影贴图
        // ===================================================================
        // 把阴影贴图切到附件布局。第 1 帧图像还是 UNDEFINED；之后的帧到达这里时，
        // 主 pass 已经把它留在 SHADER_READ_ONLY_OPTIMAL。
        RecordShadowMapBarrier(cmd,
                               m_shadowMapEverWritten ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                      : VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                               m_shadowMapEverWritten ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                      : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               m_shadowMapEverWritten ? VK_ACCESS_SHADER_READ_BIT : 0,
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

        VkClearValue shadowClear{};
        shadowClear.depthStencil.depth = 1.0f; // 1.0 = 离光源最远
        shadowClear.depthStencil.stencil = 0;

        VkRenderPassBeginInfo shadowPass{};
        shadowPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        shadowPass.renderPass = m_resources.ShadowRenderPass();
        shadowPass.framebuffer = m_resources.ShadowFramebuffer();
        shadowPass.renderArea.offset = {0, 0};
        shadowPass.renderArea.extent = {kShadowMapSize, kShadowMapSize};
        shadowPass.clearValueCount = 1;
        shadowPass.pClearValues = &shadowClear;

        vkCmdBeginRenderPass(cmd, &shadowPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.ShadowPipeline());
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            // 192 字节 = { viewProj, lightViewProj, world }。阴影 VS 只读 lightViewProj
            // 和 world（这里的 viewProj 只是没用到）。
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT,
                               0, sizeof(constants), &constants);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            vkCmdDrawIndexed(cmd, object.indexCount, 1, object.firstIndex, 0, 0);
        }
        vkCmdEndRenderPass(cmd);

        // 主 pass 在 set 0 binding 0 采样阴影贴图：把它从深度附件布局切到
        // SHADER_READ_ONLY_OPTIMAL，并让深度写入对片元阶段可见。
        RecordShadowMapBarrier(cmd,
                               VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                               VK_ACCESS_SHADER_READ_BIT);
        m_shadowMapEverWritten = true;

        // ===================================================================
        // PASS 2 —— 主 pass：相机视角，阴影贴图用 3x3 PCF 采样
        // ===================================================================
        // 附件顺序与 mainRenderPass 一致：[0] = 交换链颜色，[1] = 场景深度。
        VkClearValue clears[2]{};
        clears[0].color.float32[0] = common::kClearColor[0];
        clears[0].color.float32[1] = common::kClearColor[1];
        clears[0].color.float32[2] = common::kClearColor[2];
        clears[0].color.float32[3] = common::kClearColor[3];
        clears[1].depthStencil.depth = 1.0f;
        clears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo mainPass{};
        mainPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        mainPass.renderPass = m_resources.MainRenderPass();
        mainPass.framebuffer = m_resources.MainFramebuffers()[frame.imageIndex];
        mainPass.renderArea.offset = {0, 0};
        mainPass.renderArea.extent = extent;
        mainPass.clearValueCount = 2;
        mainPass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &mainPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.MainPipeline());
        // Set 0 = 阴影贴图 sampled image（binding 0）+ 比较采样器（binding 1）。
        const VkDescriptorSet descriptorSet = m_resources.DescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PipelineLayout(),
                                0, 1, &descriptorSet, 0, nullptr);
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16);
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            // 与阴影 pass 相同的 4 个物体、相同的 world 矩阵、相同的常量 —— 现在换成
            // 相机 viewProj；PS 把每个片元的光源空间深度与阴影贴图比较。
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT,
                               0, sizeof(constants), &constants);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            vkCmdDrawIndexed(cmd, object.indexCount, 1, object.firstIndex, 0, 0);
        }
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // 阴影贴图专用的深度 aspect 图像 barrier（texture_sampling / render_to_texture 用的
    // 颜色 helper 写死了 VK_IMAGE_ASPECT_COLOR_BIT，对 D32_SFLOAT 无效）。
    void RecordShadowMapBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                                VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = m_resources.ShadowMapImage();
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vk::Context* m_context = nullptr; // 由 DemoRunner 持有
    ShadowMapResources m_resources;
    common::float4x4 m_lightViewProj{}; // lightViewProj = Orthographic * LookAt，整个运行期固定
    bool m_shadowMapEverWritten = false; // 第 1 帧把阴影贴图从 UNDEFINED 转出来
};

} // namespace demo