// ---------------------------------------------------------------------------
// [GPU Timing] Vulkan 示例 - 逐帧录制 + 时间戳回读
//
// GpuTimingResources.h 创建 depth_test 立方体场景（render pass、framebuffer、D32 深度
// 图像、立方体顶点/索引缓冲、depth_test 管线）以及时间戳查询池；本文件负责
// 录制一帧并打印测得的 GPU 时间：
//
//   每帧（在 DrawFrame 中）：
//     1. frame = context.BeginFrame(); cmd = frame.cmd           （等 fence + 获取图像）
//     2. vkBeginCommandBuffer
//     3. RecordFrameReset(cmd)                   -> vkCmdResetQueryPool(0, 2)   "清空两个槽位"
//     4. RecordFrameBegin(cmd)                   -> vkCmdWriteTimestamp(TOP_OF_PIPE, 0) "帧开始"
//     5. depth_test 立方体 pass：render pass CLEAR 颜色 + 深度，绑定管线，推送 mvp，
//        绑定 VB/IB，vkCmdDrawIndexed(36)，vkCmdEndRenderPass
//     6. RecordFrameEnd(cmd)                     -> vkCmdWriteTimestamp(BOTTOM_OF_PIPE, 1) "帧结束"
//     7. vkEndCommandBuffer; context.EndFrame(frame)            （提交 + 呈现）
//     8. context.WaitIdle()                      -> GPU 已经写完时间戳
//     9. ms = ReadFrameMilliseconds()            -> vkGetQueryPoolResults；ticks * timestampPeriod / 1e6
//    10. std::printf("[TIMING] frame=%u ms=%.4f\n", info.frameIndex, ms); std::fflush(stdout)
//
// 输出契约（与 D3D12 孪生实现及结构化门禁检查共用）：
//   * 每个渲染帧恰好一行 "[TIMING] frame=<N> ms=<value>"，N = info.frameIndex
//     （从 0 开始，即 0 .. frames-1），ms 保留 4 位小数，直接 printf 到 stdout（不带 "[INFO]" 前缀）。
//   * [TIMING] 行数 == 渲染帧数（== runner 的 "Rendered N frames in total"）。
//   * summary 行使用 LOG_INFO（"[INFO] [gpu_timing] summary ..."），不算 [TIMING] 行。
//   * 每帧的 ms 必须是 > 0 的有限值；否则 ExitOk() 返回 false（进程以 1 退出）。
//
// 立方体 pass 本身是未修改的 depth_test，所以 --screenshot / --self-test 行为相同
//（0.723 s 处的冻结帧显示与 depth_test 相同的立方体画面）。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "GpuTimingResources.h"
#include "Log.h"
#include "VkContext.h"
#include "VkCheck.h"

namespace demo {

class GpuTimingDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time 驱动立方体旋转（与 depth_test 相同）；
    // info.frameIndex（从 0 开始）会成为 [TIMING] 行里的 frame= 值。
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time, info.frameIndex);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；此时 GPU 已空闲，打印 summary
    // 是安全的。所有 [TIMING] 行都已在 DrawFrame 内 flush。
    void Shutdown(vk::Context&) {
        if (m_frameCount > 0) {
            LOG_INFO("[gpu_timing] summary: frames=%d total_ms=%.4f avg_ms=%.4f min_ms=%.4f max_ms=%.4f",
                     m_frameCount, m_totalMs, m_totalMs / static_cast<double>(m_frameCount),
                     m_minMs, m_maxMs);
        }
        m_resources.Shutdown();
        m_context = nullptr;
    }

    // DemoRunner 在最后一帧后调用 ExitOk()；返回 false 会让进程以 1 退出。
    bool ExitOk() const { return m_timingOk; }

private:
    void RenderFrame(float time, std::uint32_t frameIndex) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链无效，跳过这一帧（固定尺寸窗口下不会发生）
        }
        VkCommandBuffer cmd = frame.cmd;

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // ---- 清空两个查询槽位，然后记录帧开始时间戳（命令列表最前面的两条命令） ----
        // 重置必须在 render pass 之外、且在任何写入该池的 vkCmdWriteTimestamp 之前执行；
        // 开始时间戳紧跟其后记录，让测量范围覆盖整个 pass。
        m_resources.RecordFrameReset(cmd);
        m_resources.RecordFrameBegin(cmd);

        // ---- depth_test 立方体 pass（与 DepthTestDemo.h 相同，未修改） ----
        // 变换：公式与结合顺序都与 D3D12 孪生实现相同，让两个窗口
        // 显示相同姿态：MVP = P * (V * W)（列向量约定）。
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            common::float3{2.6f, 2.0f, 3.4f}, common::float3{0.0f, 0.0f, 0.0f},
            common::float3{0.0f, 1.0f, 0.0f});
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        // 两个 clear value 按附件顺序：[0] = 颜色，[1] = 深度（1.0 = 最远，"空"）。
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
        pass.framebuffer = m_resources.Framebuffer(frame.imageIndex); // {颜色视图, 深度视图}
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = extent;
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.Pipeline());
        // 推送本帧的 MVP（D3D12：在根参数 0 上调用 SetGraphicsRoot32BitConstants，16 个 DWORD）。
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT,
                           0, sizeof(transform), &transform);

        // 绑定顶点缓冲（binding 0，偏移 0）与索引缓冲（uint16 索引）。
        VkDeviceSize vertexOffset = 0;
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkBuffer indexBuffer = m_resources.IndexBuffer();
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, indexBuffer, 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, GpuTimingResources::kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // ---- 帧结束时间戳（整个 render pass 之后，仍在命令缓冲内） ----
        m_resources.RecordFrameEnd(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);

        // 时间戳写入在 GPU 上与命令缓冲其余部分一起执行。请求查询结果前先等
        // GPU：没有 WaitIdle() 时查询可能还没写入（或第 0 帧时仍是上一帧的值）。
        m_context->WaitIdle();
        const double ms = m_resources.ReadFrameMilliseconds();

        // 每个渲染帧向普通 stdout 打印一行固定格式（带 [INFO] 标签会被日志解析器当成
        // 普通日志行；[TIMING] 前缀才是计时记录）。
        std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms);
        std::fflush(stdout); // 重定向时 stdout 是全缓冲：每行都要 flush

        // 自检：时间戳对产生 <= 0 ms 或 NaN 说明测量坏了
        //（查询从未写入、单位错误、计数器回绕……）。只记录一次日志，并在退出时让进程失败。
        if (!std::isfinite(ms) || ms <= 0.0) {
            if (m_timingOk) {
                LOG_ERROR("[gpu_timing] invalid GPU time on frame %u: ms=%.6f (begin/end timestamps not increasing?)",
                          frameIndex, ms);
            }
            m_timingOk = false;
        } else {
            m_totalMs += ms;
            if (ms < m_minMs) m_minMs = ms;
            if (ms > m_maxMs) m_maxMs = ms;
        }
        ++m_frameCount;
    }

    vk::Context* m_context = nullptr; // 由 DemoRunner 持有
    GpuTimingResources m_resources;

    // 供最后一行 [INFO] summary 使用的统计
    int m_frameCount = 0;
    double m_totalMs = 0.0;
    double m_minMs = (std::numeric_limits<double>::max)(); // 加括号规避 Windows.h 的 max() 宏
    double m_maxMs = 0.0;
    bool m_timingOk = true;
};

} // namespace demo