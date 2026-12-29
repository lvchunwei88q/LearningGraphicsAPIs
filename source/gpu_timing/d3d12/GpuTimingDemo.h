// ---------------------------------------------------------------------------
// [GPU Timing] D3D12 example — per-frame recording + timestamp readback
//
// GpuTimingResources.h creates the depth_test cube scene (root signature, D32 depth buffer,
// cube vertex/index buffers, depth_test PSO) plus the timestamp query heap and its readback
// buffer; this file records one frame and prints the measured GPU time:
//
//   per frame (in DrawFrame):
//     1. slot = context.BeginFrame(); cmdList = resources.BeginRecording(slot)
//     2. RecordFrameBegin(cmdList)                 -> EndQuery(TIMESTAMP, 0)  "frame start"
//     3. the depth_test cube pass: back buffer PRESENT->RENDER_TARGET, bind RTV+DSV, clear both,
//        root signature + PSO, b0 = mvp, IA buffers, DrawIndexedInstanced(36), back to PRESENT
//     4. RecordFrameEndAndResolve(cmdList)         -> EndQuery(TIMESTAMP, 1) "frame end"
//                                                     + ResolveQueryData(0, 2) -> readback buffer
//     5. cmdList->Close(); context.EndFrame(slot, cmdList)   (ExecuteCommandLists + Present)
//     6. context.WaitForGpu()                      -> fence wait: the resolve has completed
//     7. ms = ReadFrameMilliseconds()              -> (end - begin) * 1000 / frequency
//     8. std::printf("[TIMING] frame=%u ms=%.4f\n", info.frameIndex, ms); fflush(stdout)
//
// Output contract (shared with the Vulkan twin and the structural gate check):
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
#include "CommonMath.h"
#include "D3D12Context.h"
#include "GpuTimingResources.h"
#include "Log.h"

namespace demo {

class GpuTimingDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time drives the cube rotation (identical to depth_test);
    // info.frameIndex (0-based) becomes the frame= value of the [TIMING] line.
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time, info.frameIndex);
    }

    // Called by DemoRunner after its WaitForGpu(); the GPU is already idle here, so printing
    // the summary is safe. All [TIMING] lines were flushed inside DrawFrame.
    void Shutdown(d3d12::Context&) {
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
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // ---- frame start timestamp: the first command in the list ----
        m_resources.RecordFrameBegin(cmdList);

        // ---- depth_test cube pass (unchanged from DepthTestDemo.h) ----
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER toRenderTarget{};
        toRenderTarget.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRenderTarget.Transition.pResource = backBuffer;
        toRenderTarget.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_resources.DsvHandle();
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.PipelineState());

        // Same camera + spin as depth_test: mvp = P * V * W (column-vector convention).
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));

        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        const D3D12_VERTEX_BUFFER_VIEW vb = m_resources.VertexBufferView();
        const D3D12_INDEX_BUFFER_VIEW ib = m_resources.IndexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &vb);
        cmdList->IASetIndexBuffer(&ib);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(GpuTimingResources::kCubeIndexCount, 1, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // ---- frame end timestamp + resolve into the readback buffer (still inside the command list) ----
        m_resources.RecordFrameEndAndResolve(cmdList);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);

        // The resolve runs on the GPU with the rest of the command list. Wait for the queue fence
        // before Map(): without WaitForGpu() the readback buffer could still hold the previous
        // frame's values (or garbage on the first frame).
        m_context->WaitForGpu();
        const double ms = m_resources.ReadFrameMilliseconds();

        // One fixed-format line per rendered frame on plain stdout (the [INFO] tag would make a
        // log parser treat it as an ordinary log line; the [TIMING] prefix is the timing record).
        std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms);
        std::fflush(stdout); // stdout is fully buffered when redirected: flush each line

        // Self-check: a timestamp pair that produced <= 0 ms or a NaN means the measurement broke
        // (query not resolved, wrong frequency, ...). Log once and fail the process at exit.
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

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    GpuTimingResources m_resources;

    // statistics for the closing [INFO] summary line
    int m_frameCount = 0;
    double m_totalMs = 0.0;
    double m_minMs = (std::numeric_limits<double>::max)(); // parenthesized: <windows.h> defines a max() macro
    double m_maxMs = 0.0;
    bool m_timingOk = true;
};

} // namespace demo