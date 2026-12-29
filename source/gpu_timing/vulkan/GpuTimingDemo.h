// ---------------------------------------------------------------------------
// [GPU Timing] Vulkan example - per-frame recording + timestamp readback
//
// GpuTimingResources.h creates the depth_test cube scene (render pass, framebuffers, D32 depth
// image, cube vertex/index buffers, depth_test pipeline) plus the timestamp query pool; this file
// records one frame and prints the measured GPU time:
//
//   per frame (in DrawFrame):
//     1. frame = context.BeginFrame(); cmd = frame.cmd           (wait on fence + acquire image)
//     2. vkBeginCommandBuffer
//     3. RecordFrameReset(cmd)                   -> vkCmdResetQueryPool(0, 2)   "clear both slots"
//     4. RecordFrameBegin(cmd)                   -> vkCmdWriteTimestamp(TOP_OF_PIPE, 0) "frame start"
//     5. the depth_test cube pass: render pass CLEAR of color + depth, bind pipeline, push mvp,
//        bind VB/IB, vkCmdDrawIndexed(36) , vkCmdEndRenderPass
//     6. RecordFrameEnd(cmd)                     -> vkCmdWriteTimestamp(BOTTOM_OF_PIPE, 1) "frame end"
//     7. vkEndCommandBuffer; context.EndFrame(frame)            (submit + present)
//     8. context.WaitIdle()                      -> timestamps have been written by the GPU
//     9. ms = ReadFrameMilliseconds()            -> vkGetQueryPoolResults; ticks * timestampPeriod / 1e6
//    10. std::printf("[TIMING] frame=%u ms=%.4f\n", info.frameIndex, ms); std::fflush(stdout)
//
// Output contract (shared with the D3D12 twin and the structural gate check):
//   * exactly ONE "[TIMING] frame=<N> ms=<value>" line per rendered frame, N = info.frameIndex
//     (0-based, so 0 .. frames-1), ms with 4 decimals, plain printf on stdout (NO "[INFO]" prefix).
//   * number of [TIMING] lines == number of rendered frames (== the runner's "Rendered N frames in total").
//   * the summary line uses LOG_INFO ("[INFO] [gpu_timing] summary ...") and is NOT a [TIMING] line.
//   * every frame's ms must be > 0 and finite; otherwise ExitOk() returns false (process exits 1).
//
// The cube pass itself is depth_test unchanged, so --screenshot / --self-test behave the same
// way (the frozen frame at 0.723 s shows the same cube image as depth_test).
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

    // info.time drives the cube rotation (identical to depth_test);
    // info.frameIndex (0-based) becomes the frame= value of the [TIMING] line.
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time, info.frameIndex);
    }

    // Called by DemoRunner after WaitIdle(); the GPU is already idle here, so printing the
    // summary is safe. All [TIMING] lines were flushed inside DrawFrame.
    void Shutdown(vk::Context&) {
        if (m_frameCount > 0) {
            LOG_INFO("[gpu_timing] summary: frames=%d total_ms=%.4f avg_ms=%.4f min_ms=%.4f max_ms=%.4f",
                     m_frameCount, m_totalMs, m_totalMs / static_cast<double>(m_frameCount),
                     m_minMs, m_maxMs);
        }
        m_resources.Shutdown();
        m_context = nullptr;
    }

    // DemoRunner calls ExitOk() after the last frame; returning false makes the process exit 1.
    bool ExitOk() const { return m_timingOk; }

private:
    void RenderFrame(float time, std::uint32_t frameIndex) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }
        VkCommandBuffer cmd = frame.cmd;

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // ---- clear both query slots, then frame start timestamp (first commands in the list) ----
        // The reset must happen outside a render pass and before any vkCmdWriteTimestamp into the
        // pool; the start timestamp is recorded right after it so the range covers the whole pass.
        m_resources.RecordFrameReset(cmd);
        m_resources.RecordFrameBegin(cmd);

        // ---- depth_test cube pass (unchanged from DepthTestDemo.h) ----
        // Transform: the same formula, in the same association order, as the D3D12 twin, so both
        // windows show the same pose: MVP = P * (V * W) (column-vector convention).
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
        pass.renderArea.extent = extent;
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.Pipeline());
        // Push this frame's MVP (D3D12: SetGraphicsRoot32BitConstants on root parameter 0, 16 DWORDs).
        vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT,
                           0, sizeof(transform), &transform);

        // Bind the vertex buffer (binding 0, offset 0) and the index buffer (uint16 indices).
        VkDeviceSize vertexOffset = 0;
        const VkBuffer vertexBuffer = m_resources.VertexBuffer();
        const VkBuffer indexBuffer = m_resources.IndexBuffer();
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, indexBuffer, 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, GpuTimingResources::kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        // ---- frame end timestamp (after the whole render pass, still inside the command buffer) ----
        m_resources.RecordFrameEnd(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);

        // The timestamp writes run on the GPU together with the rest of the command buffer. Wait for
        // the GPU before asking for the query results: without WaitIdle() the queries could still be
        // unwritten (or hold the previous frame's values on frame 0).
        m_context->WaitIdle();
        const double ms = m_resources.ReadFrameMilliseconds();

        // One fixed-format line per rendered frame on plain stdout (the [INFO] tag would make a
        // log parser treat it as an ordinary log line; the [TIMING] prefix is the timing record).
        std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms);
        std::fflush(stdout); // stdout is fully buffered when redirected: flush each line

        // Self-check: a timestamp pair that produced <= 0 ms or a NaN means the measurement broke
        // (query never written, wrong unit, wrapped counter, ...). Log once and fail the process at exit.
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

    vk::Context* m_context = nullptr; // owned by DemoRunner
    GpuTimingResources m_resources;

    // statistics for the closing [INFO] summary line
    int m_frameCount = 0;
    double m_totalMs = 0.0;
    double m_minMs = (std::numeric_limits<double>::max)(); // parentheses dodge Windows.h's max() macro
    double m_maxMs = 0.0;
    bool m_timingOk = true;
};

} // namespace demo