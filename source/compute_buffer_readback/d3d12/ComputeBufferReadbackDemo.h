// ---------------------------------------------------------------------------
// [Compute Buffer Readback] D3D12 示例 —— 每帧录制
//
// 有趣的部分只发生一次：在第一个 DrawFrame 上：
//   ComputeBufferReadbackResources::RunValidation() 录制并提交计算 Dispatch、
//   UAV barrier、拷贝进 READBACK 堆的 CopyBufferRegion，等待 fence，并把
//   1024 个 float4 结果与 CPU 参考比较（容差 0）。其结果决定 ExitOk()。
//
// 之后每帧只用全屏三角形（compute_readback_present.hlsl）把已验证的输出缓冲
// 画成 32x32 色块。输出缓冲在一次性验证命令列表末尾已转换到
// PIXEL_SHADER_RESOURCE，因此 present pass 只把它作为 SRV 绑定；没有每帧计算、
// 没有每帧转换、也没有每帧回读。画面故意是静态的（--freeze-time 没有视觉效果），
// 因此截图可复现，验证结果与帧时序无关。
//
// --expect-failure（负向对照）：
//   ConfigureExpectFailure(true) 让第一个 DrawFrame 告诉着色器去掉最后一个元素
//   X 通道上最后的 +1。回读比较必须报告恰好该不匹配（元素 1023，通道 0，delta -1.0）
//   并返回非零退出码；IsFinished() 在第一帧后结束运行，使负向对照迅速退出而
//   不需要 --frames。
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include "AppCommon.h"
#include "Check.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ComputeBufferReadbackResources.h"

namespace demo {

class ComputeBufferReadbackDemo {
public:
    // 解析到 --expect-failure 时，在 Init 之后、第一个 DrawFrame 之前由 DemoRunner 调用。
    // 此时 GPU 侧还没运行任何东西，只需保存标志。
    void ConfigureExpectFailure(bool expectFailure) {
        m_expectFailure = expectFailure;
        if (m_expectFailure) {
            LOG_INFO("[ComputeReadback] --expect-failure: negative control enabled; the shader will drop +1 on the last element's X channel and the run must exit non-zero");
        }
    }

    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    void DrawFrame(d3d12::Context&, const common::FrameInfo&) {
        // 一次性 GPU 计算 + 回读 + 数值验证在第一个帧发生，在 DemoRunner 已传递
        // --expect-failure（ConfigureExpectFailure）之后、输出缓冲呈现之前。
        // 这是计算着色器运行的唯一位置。
        if (!m_resources.ValidationRan()) {
            m_resources.RunValidation(m_expectFailure);
        }
        RenderPresentFrame();
    }

    // 在 WaitForGpu() 之后由 DemoRunner 调用；这里只释放 demo 拥有的资源。
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

    // --expect-failure 是负向对照：回读检查应该失败，因此第一帧呈现后
    // 就停止，而不是等待 --frames 或关闭窗口。
    // 正常运行会保持打开直到达到 --frames 或用户关闭窗口。
    bool IsFinished() const { return m_expectFailure && m_resources.ValidationRan(); }

    // 仅当正常回读验证匹配全部 1024 个元素时为 true。对于
    // --expect-failure 它始终为 false，使 DemoRunner 返回退出码 1（故意的
    // 不匹配不能被误认为成功）。
    bool ExitOk() const { return m_resources.ExitOk(); }

private:
    void RenderPresentFrame() {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // 重置后的命令列表会忘记描述符堆；在绑定 root 参数 0 之前设置
        // 保存输出 SRV（条目 [2]）的那个 CBV_SRV_UAV 堆。
        ID3D12DescriptorHeap* heaps[] = {m_resources.DescriptorHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);

        // --- 后台缓冲：PRESENT -> RENDER_TARGET（swap chain 以 PRESENT 状态交还缓冲）---
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER toRenderTarget{};
        toRenderTarget.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRenderTarget.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        toRenderTarget.Transition.pResource = backBuffer;
        toRenderTarget.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // --- 绑定单个 RTV，清屏，并按当前后台缓冲尺寸设置 viewport/scissor ---
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);

        D3D12_VIEWPORT viewport{};
        viewport.TopLeftX = 0.0f;
        viewport.TopLeftY = 0.0f;
        viewport.Width = static_cast<float>(m_context->Width());
        viewport.Height = static_cast<float>(m_context->Height());
        viewport.MinDepth = 0.0f;
        viewport.MaxDepth = 1.0f;
        cmdList->RSSetViewports(1, &viewport);

        D3D12_RECT scissor{};
        scissor.left = 0;
        scissor.top = 0;
        scissor.right = static_cast<LONG>(m_context->Width());
        scissor.bottom = static_cast<LONG>(m_context->Height());
        cmdList->RSSetScissorRects(1, &scissor);

        // --- present pass：全屏三角形，把计算输出缓冲作为 StructuredBuffer t0 读取 ---
        // 输出缓冲被一次性验证命令列表留在 PIXEL_SHADER_RESOURCE（验证时它在 COPY_SOURCE
        // 下被拷出，然后转换到此处）。从此以后它只被读取，因此输出缓冲不需要每帧转换
        // 或 UAV barrier。
        cmdList->SetGraphicsRootSignature(m_resources.PresentRootSignature());
        cmdList->SetPipelineState(m_resources.PresentPipelineState());
        // Root 参数 0：SRV 表（t0）-> 描述符堆条目 [2]（输出缓冲，只读）。
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.OutputSrvTableHandle());
        // 没有顶点/索引缓冲，也没有输入布局：VSMain 由 SV_VertexID 生成位置。
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // --- 后台缓冲：RENDER_TARGET -> PRESENT，使 EndFrame -> Present 能交还它 ---
        D3D12_RESOURCE_BARRIER toPresent{};
        toPresent.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toPresent.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        toPresent.Transition.pResource = backBuffer;
        toPresent.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toPresent.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toPresent.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toPresent);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr;
    ComputeBufferReadbackResources m_resources;
    bool m_expectFailure = false;
};

} // namespace demo