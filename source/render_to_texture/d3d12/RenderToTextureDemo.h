// ---------------------------------------------------------------------------
// [Render To Texture] D3D12 示例 —— 逐帧录制（两个 pass）
//
// RenderToTextureResources.h 一次性创建所有内容（两个根签名、两个 PSO、离屏 RGBA8
// 颜色 + D32 深度 + RTV/DSV/SRV、立方体缓冲）；本文件录制两个 pass：
//
//   PASS 1 —— 场景 -> 离屏纹理
//     绑定离屏 RTV + DSV，清屏两者，绑定场景根签名 / PSO，把与 depth_test 相同的
//     mvp 作为 64 字节 b0 根常量上传，绘制索引立方体。
//     屏障：离屏颜色 RENDER_TARGET -> PIXEL_SHADER_RESOURCE。
//
//   PASS 2 —— 离屏纹理 -> 后台缓冲
//     屏障：后台缓冲 PRESENT -> RENDER_TARGET。
//     只绑定后台缓冲 RTV（pDSV = nullptr：present pass 不需要深度），清屏，
//     绑定 present 根签名 / PSO，绑定 SRV 描述符表，绘制全屏三角形
//     （DrawInstanced(3, 1, 0, 0)，无顶点缓冲）。
//     屏障：后台缓冲 RENDER_TARGET -> PRESENT。
//     屏障：离屏颜色 PIXEL_SHADER_RESOURCE -> RENDER_TARGET（为下一帧 pass 1 做准备）。
//
// 每个屏障存在的原因：
//   D3D12 资源不能同时既是 RTV 写入目标又是 SRV 读取源。离屏纹理在帧开始时处于
//   RENDER_TARGET（pass 1 写入它），必须在 pass 2 采样前转到 PIXEL_SHADER_RESOURCE，
//   并在下一帧 pass 1 再次写入前转回 RENDER_TARGET。省略任一转换都是资源状态错误，
//   debug layer 会报告，GPU 也可能错误地执行。
//   后台缓冲遵循标准 swap chain 规则：帧开始时为 PRESENT（swap chain 在 Present 后
//   交回），pass 2 绘制期间为 RENDER_TARGET，EndFrame -> Present 时再次回到 PRESENT。
//   每一帧（包括第一帧）都需要 PRESENT -> RENDER_TARGET（swap chain 缓冲初始即为 PRESENT）。
//   离屏深度缓冲从不改变用途（只作为 DSV），因此保持在 DEPTH_WRITE，不需要任何屏障。
//
// 每帧绘制调用：2 次（立方体一次 DrawIndexedInstanced，全屏 present 三角形一次 DrawInstanced）。
// ---------------------------------------------------------------------------
//
// Draw calls per frame: 2 (one DrawIndexedInstanced for the cube, one DrawInstanced for the
// fullscreen present triangle).
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>

#include "AppCommon.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "RenderToTextureResources.h"

namespace demo {

class RenderToTextureDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time 像 depth_test 一样驱动立方体旋转（--freeze-time 可固定它）。
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitForGpu() 之后调用；这里只释放 demo 自己的资源。
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // 两个渲染目标（离屏纹理和后台缓冲）都是完整的 1280x720 窗口，
        // 因此一个视口 + 剪刀矩形可同时服务本命令列表上的两个 pass。
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        // ===================================================================
        // PASS 1：把立方体画进离屏 RGBA8 纹理（+ 离屏 D32 深度）
        // ===================================================================
        const D3D12_CPU_DESCRIPTOR_HANDLE offscreenRtv = m_resources.OffscreenRtvHandle();
        const D3D12_CPU_DESCRIPTOR_HANDLE offscreenDsv = m_resources.OffscreenDsvHandle();
        cmdList->OMSetRenderTargets(1, &offscreenRtv, FALSE, &offscreenDsv);
        cmdList->ClearRenderTargetView(offscreenRtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(offscreenDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        // 重置后的命令列表会忘记根签名、PSO 和描述符堆：每个 pass 都要重新绑定。
        cmdList->SetGraphicsRootSignature(m_resources.SceneRootSignature());
        cmdList->SetPipelineState(m_resources.ScenePipelineState());

        // 与 depth_test 相同的相机 / 动画 / MVP 组装，因此本 demo 的冻结截图
        // 显示与 d3d12_depth_test 相同的立方体姿态，只是多了表面光带。
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));

        // 场景根常量 b0：16 个 DWORD = 64 字节（同 depth_test）。
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(RenderToTextureResources::kCubeIndexCount, 1, 0, 0, 0);

        // 离屏纹理刚作为渲染目标写入；pass 2 将把它作为 SRV 采样，
        // 因此转换 RENDER_TARGET -> PIXEL_SHADER_RESOURCE。
        D3D12_RESOURCE_BARRIER offscreenBarrier{};
        offscreenBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        offscreenBarrier.Transition.pResource = m_resources.OffscreenColor();
        offscreenBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        offscreenBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        offscreenBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmdList->ResourceBarrier(1, &offscreenBarrier);

        // ===================================================================
        // PASS 2：把离屏纹理呈现到后台缓冲
        // ===================================================================
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER toRenderTarget{};
        toRenderTarget.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRenderTarget.Transition.pResource = backBuffer;
        toRenderTarget.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        // Present pass 没有深度附件：pass 设 pDSV = nullptr，PSO 也关闭深度。
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);

        cmdList->SetGraphicsRootSignature(m_resources.PresentRootSignature());
        cmdList->SetPipelineState(m_resources.PresentPipelineState());

        // 必须在绑定描述符表之前先设置 SRV 堆，否则 debug layer 会报告无效描述符句柄。
        // 
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.OffscreenSrvTableHandle());

        // 没有顶点/索引缓冲：VSMain 把 SV_VertexID 0..2 变成全屏三角形。
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // 后台缓冲回到 PRESENT，供 EndFrame 中 swap chain 的 Present 使用。
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // 离屏纹理回到 RENDER_TARGET，使下一帧 pass 1 可以再次写入。
        // 该屏障在读取它的 present 绘制之后发出，因此执行顺序为：
        // 写（pass 1）-> 读（pass 2）-> 写（下一帧）。
        offscreenBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        offscreenBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &offscreenBarrier);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    RenderToTextureResources m_resources;
};

} // namespace demo