// ---------------------------------------------------------------------------
// [GPU Timing] D3D12 示例 —— 逐帧录制 + 时间戳回读
//
// GpuTimingResources.h 创建 depth_test 立方体场景（根签名、D32 深度缓冲、
// 立方体顶点/索引缓冲、depth_test PSO）以及时间戳查询堆和它的回读
// 缓冲；本文件负责录制一帧并打印测得的 GPU 时间：
//
//   每帧（在 DrawFrame 中）：
//     1. slot = context.BeginFrame(); cmdList = resources.BeginRecording(slot)
//     2. RecordFrameBegin(cmdList)                 -> EndQuery(TIMESTAMP, 0)  "帧开始"
//     3. depth_test 立方体 pass：后备缓冲 PRESENT->RENDER_TARGET，绑定 RTV+DSV，两者都清屏，
//        根签名 + PSO，b0 = mvp，IA 缓冲，DrawIndexedInstanced(36)，再切回 PRESENT
//     4. RecordFrameEndAndResolve(cmdList)         -> EndQuery(TIMESTAMP, 1) "帧结束"
//                                                     + ResolveQueryData(0, 2) -> 回读缓冲
//     5. cmdList->Close(); context.EndFrame(slot, cmdList)   （ExecuteCommandLists + Present）
//     6. context.WaitForGpu()                      -> fence 等待：解析已经完成
//     7. ms = ReadFrameMilliseconds()              -> (end - begin) * 1000 / frequency
//     8. std::printf("[TIMING] frame=%u ms=%.4f\n", info.frameIndex, ms); fflush(stdout)
//
// 输出契约（与 Vulkan 孪生实现及结构化门禁检查共用）：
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

    // info.time 驱动立方体旋转（与 depth_test 相同）；
    // info.frameIndex（从 0 开始）会成为 [TIMING] 行里的 frame= 值。
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time, info.frameIndex);
    }

    // 由 DemoRunner 在它自己的 WaitForGpu() 之后调用；此时 GPU 已空闲，打印 summary
    // 是安全的。所有 [TIMING] 行都已在 DrawFrame 内 flush。
    void Shutdown(d3d12::Context&) {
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
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // ---- 帧开始时间戳：命令列表里的第一条命令 ----
        m_resources.RecordFrameBegin(cmdList);

        // ---- depth_test 立方体 pass（与 DepthTestDemo.h 相同，未修改） ----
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

        // 与 depth_test 相同的相机 + 旋转：mvp = P * V * W（列向量约定）。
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

        // ---- 帧结束时间戳 + 解析进回读缓冲（仍在命令列表内） ----
        m_resources.RecordFrameEndAndResolve(cmdList);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);

        // 解析在 GPU 上与命令列表其余部分一起执行。Map() 之前先等队列 fence：
        // 没有 WaitForGpu() 时，回读缓冲可能仍装着上一帧的值（首帧则是垃圾数据）。
        m_context->WaitForGpu();
        const double ms = m_resources.ReadFrameMilliseconds();

        // 每个渲染帧向普通 stdout 打印一行固定格式（带 [INFO] 标签会被日志解析器当成
        // 普通日志行；[TIMING] 前缀才是计时记录）。
        std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms);
        std::fflush(stdout); // 重定向时 stdout 是全缓冲：每行都要 flush

        // 自检：时间戳对产生 <= 0 ms 或 NaN 说明测量坏了（查询没解析、频率错误……）。
        // 只记录一次日志，并在退出时让进程失败。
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

    d3d12::Context* m_context = nullptr; // 由 DemoRunner 持有
    GpuTimingResources m_resources;

    // 供最后一行 [INFO] summary 使用的统计
    int m_frameCount = 0;
    double m_totalMs = 0.0;
    double m_minMs = (std::numeric_limits<double>::max)(); // 加括号：<windows.h> 定义了 max() 宏
    double m_maxMs = 0.0;
    bool m_timingOk = true;
};

} // namespace demo