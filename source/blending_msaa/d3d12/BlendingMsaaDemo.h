// ---------------------------------------------------------------------------
// [Blending + MSAA] D3D12 示例 —— 逐帧录制
//
// BlendingMsaaResources.h 一次性创建所有内容（根签名、4x MSAA 颜色/深度目标 +
// TEXTURE2DMS 视图、立方体/四边形缓冲、不透明 + 透明 PSO）。本文件录制一帧：
//
//   PASS 1 —— 不透明场景进入 4x MSAA 目标
//     OMSetRenderTargets(1, &msaaRtv, FALSE, &msaaDsv)
//     ClearRenderTargetView(msaaRtv, kClearColor) ; ClearDepthStencilView(msaaDsv, 1.0)
//     PSO = 不透明（关闭混合，深度 LESS + write ALL，剔除 BACK）
//     b0 根常量 = mvpCube = P * V * RotateY(t*0.8) * RotateX(t*0.48)
//     IASetVertexBuffers(cube, VertexPCA 28B) + IASetIndexBuffer(uint16)
//     DrawIndexedInstanced(36, 1, 0, 0, 0)       -> 12 个三角形，缩放到 0.9 的 depth_test 立方体
//
//   PASS 2 —— 透明四边形进入同一组 MSAA 目标，在所有不透明几何之后
//     PSO = 透明（混合 SRC_ALPHA/INV_SRC_ALPHA + ADD，深度 LESS + write ZERO，剔除 NONE）
//     b0 根常量 = mvpQuads = P * V        （四边形顶点已在世界空间）
//     IASetVertexBuffers(quads)                   （无索引缓冲）
//     DrawInstanced(30, 1, 0, 0)                  -> 5 个四边形 * 2 个三角形，固定远->近顺序
//
//   RESOLVE —— 把 4x MSAA 颜色目标变成单采样后台缓冲
//     BARRIER 1：MSAA 颜色   RENDER_TARGET  -> RESOLVE_SOURCE
//     BARRIER 2：后台缓冲    PRESENT        -> RESOLVE_DEST
//     ResolveSubresource(backBuffer, 0, msaaColor, 0, R8G8B8A8_UNORM)   // 平均每像素 4 个采样
//     BARRIER 3：后台缓冲    RESOLVE_DEST   -> PRESENT
//     BARRIER 4：MSAA 颜色   RESOLVE_SOURCE -> RENDER_TARGET           // 为下一帧准备
//     （MSAA 深度无需屏障：整个生命周期留在 DEPTH_WRITE。）
//   EndFrame -> Present。
//
// 为什么每个屏障都需要：
//   * MSAA 颜色目标在两次绘制期间作为渲染目标写入。D3D12 必须知道它下一次用途是
//     解析的 SOURCE，因此 RENDER_TARGET -> RESOLVE_SOURCE；解析后回到 RENDER_TARGET
//     供下一帧清屏/绘制。
//   * swap-chain 后台缓冲初始为 PRESENT 状态；ResolveSubresource 把它作为 RESOLVE_DEST 写入，
//     Present 需要它回到 PRESENT。没有这两次转换，debug layer 会报告状态不匹配，
//     解析/Present 非法。
//   * D3D12 在 Present 时不会自动解析 MSAA（不同于某些旧隐式路径），且 swap chain 后台缓冲
//     不能是多重采样——因此 ResolveSubresource 是必需的。
//
// 可选开关（未实现为 CLI 参数；本示例始终运行 4x MSAA + 混合）：
//   * 关闭混合：不透明 PSO 已经用 BlendEnable = FALSE；在透明 PSO 上设 BlendEnable = FALSE
//     会让四边形按绘制顺序互相覆盖（最近的最后画）并看似不透明。
//   * 关闭 MSAA：设 BlendingMsaaResources::kSampleCount = 1，把两个资源的 SampleDesc 和两个
//     PSO 的 SampleDesc 都改为 {1, 0}，把 RTV/DSV 视图从 TEXTURE2DMS 改为 TEXTURE2D，
//     然后跳过 resolve：在 PRESENT -> RENDER_TARGET 屏障后直接渲染到后台缓冲 RTV
//     （之后再做 RENDER_TARGET -> PRESENT）。
//
// 每帧工作：1 次索引绘制（36 索引）+ 1 次非索引绘制（30 顶点）+ 1 次 resolve。
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "BlendingMsaaResources.h"

namespace demo {

class BlendingMsaaDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time 驱动不透明立方体旋转（--freeze-time 为截图固定相位）。
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitForGpu() 之后调用；释放 demo 自己的 GPU 资源。
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // 每帧矩阵。与 depth_test 相同的相机；立方体绕 Y 旋转并绕 X 倾斜
        // （角度基于 time，动画与帧率无关），透明四边形是静态世界空间 billboard，由 P*V 观察。
        // transparent quads are static world-space billboards viewed through P*V.
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = CameraView();
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = CameraProjection(aspect);
        const common::float4x4 mvpCube = common::Multiply(projection, common::Multiply(view, world));
        const common::float4x4 mvpQuads = common::Multiply(projection, view);

        // ===================================================================
        // MSAA 渲染 pass：绑定 4x 颜色 RTV + 4x 深度 DSV，清屏两者并绘制
        // ===================================================================
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_resources.MsaaRtvHandle();
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_resources.MsaaDsvHandle();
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
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // -------- PASS 1：不透明立方体（关闭混合，深度 LESS + write ALL）--------
        // 最先绘制，使颜色和深度缓冲在任何透明片元混合前就包含完整不透明场景
        // （说明见 BlendingMsaaResources.h）。
        cmdList->SetPipelineState(m_resources.OpaquePipelineState());
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvpCube, 0); // b0: 64-byte mvp
        const D3D12_VERTEX_BUFFER_VIEW cubeVbv = m_resources.CubeVertexBufferView();
        const D3D12_INDEX_BUFFER_VIEW cubeIbv = m_resources.CubeIndexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &cubeVbv);
        cmdList->IASetIndexBuffer(&cubeIbv);
        cmdList->DrawIndexedInstanced(BlendingMsaaResources::kCubeIndexCount, 1, 0, 0, 0);

        // -------- PASS 2：透明四边形（混合 SRC_ALPHA/INV_SRC_ALPHA，关闭深度写入）--------
        // 只切换 PSO 就改变固定功能状态：着色器对和输入布局保持不变。
        // 四边形已在世界空间，所以 b0 mvp 就是 P*V。
        cmdList->SetPipelineState(m_resources.TransparentPipelineState());
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvpQuads, 0);
        const D3D12_VERTEX_BUFFER_VIEW quadVbv = m_resources.QuadVertexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &quadVbv);
        // 无索引缓冲：30 个顶点 = 5 个四边形 * 2 个三角形，按远 -> 近存储并绘制。
        cmdList->DrawInstanced(BlendingMsaaResources::kQuadVertexCount, 1, 0, 0);

        // ===================================================================
        // 解析 4x MSAA 颜色 -> 单采样后台缓冲，使用显式屏障
        // ===================================================================
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

        // BARRIER 1：MSAA 颜色离开渲染目标状态，成为 resolve 源。
        barrier.Transition.pResource = m_resources.MsaaColor();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        cmdList->ResourceBarrier(1, &barrier);

        // BARRIER 2：swap-chain 后台缓冲成为 resolve 目标。
        barrier.Transition.pResource = backBuffer;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        cmdList->ResourceBarrier(1, &barrier);

        // ResolveSubresource 把每个像素的 4 个采样平均到单采样后台缓冲。
        // Format = R8G8B8A8_UNORM 匹配两个资源；subresource 0 = mip 0 / array 0。
        cmdList->ResolveSubresource(backBuffer, 0, m_resources.MsaaColor(), 0,
                                    BlendingMsaaResources::kMsaaColorFormat);

        // BARRIER 3：后台缓冲回到 PRESENT，供 EndFrame -> Present。
        barrier.Transition.pResource = backBuffer;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &barrier);

        // BARRIER 4：MSAA 颜色回到 RENDER_TARGET，供下一帧清屏 + 绘制。
        barrier.Transition.pResource = m_resources.MsaaColor();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &barrier);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    BlendingMsaaResources m_resources;
};

} // namespace demo