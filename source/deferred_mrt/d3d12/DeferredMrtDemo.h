// ---------------------------------------------------------------------------
// [Deferred MRT] D3D12 示例 —— 逐帧录制（两个 pass）
//
// DeferredMrtResources.h 一次性创建全部内容（两套根签名、两个 PSO、两个 G-buffer
// 颜色目标 + 深度 + RTV/DSV/SRV 堆、立方体缓冲）；本文件录制两个 pass：
//
//   PASS 1 —— G-buffer（立方体 -> 2 个颜色目标 + 深度）
//     OMSetRenderTargets(2, {albedo RTV, normal RTV}, FALSE, &depth DSV)，把两个颜色目标清屏，
//     深度清为 1.0，绑定 G-buffer 根签名 / PSO，把 {mvp, world} 作为 b0 的 32 个
//     DWORD root constants 上传，画 36 索引的立方体。像素着色器写 SV_Target0（albedo）
//     和 SV_Target1（世界法线，编码为 *0.5+0.5）。
//     提交一批 ResourceBarrier，包含三个迁移：
//       albedo : RENDER_TARGET       -> PIXEL_SHADER_RESOURCE
//       normal : RENDER_TARGET       -> PIXEL_SHADER_RESOURCE
//       depth  : DEPTH_WRITE         -> PIXEL_SHADER_RESOURCE
//
//   PASS 2 —— 光照（全屏三角形读 G-buffer + 深度 -> 后备缓冲）
//     Barrier：后备缓冲 PRESENT -> RENDER_TARGET。
//     OMSetRenderTargets(1, &backBufferRTV, FALSE, nullptr)（pDSV = nullptr），清屏，绑定
//     光照根签名 / PSO，设置 SRV 堆和描述符表 t0..t2，画全屏三角形
//     （DrawInstanced(3, 1, 0, 0)，无顶点缓冲）。左半边显示
//     由 albedo+normal 得到的 N.L 光照；右半边把作为 SRV 采样的线性化深度可视化，
//     证明深度迁移生效。
//     Barrier：后备缓冲 RENDER_TARGET -> PRESENT。
//     把三个 G-buffer 迁移反向（PIXEL_SHADER_RESOURCE -> RENDER_TARGET / DEPTH_WRITE），
//     这样下一帧的 pass 1 才能再次写入它们。
//
// 每个 barrier 存在的原因：
//   D3D12 资源状态按资源跟踪；一个资源不能同时既是 RTV 写入目标
//   （或 DSV 写入目标）又是 SRV 读取源。G-buffer 颜色目标在 pass 1 里作为
//   RENDER_TARGET 被清/写，在 pass 2 里作为 SRV 被采样；深度纹理在 pass 1 里
//   经其 DSV（DEPTH_WRITE）写入，在 pass 2 里经 R32_FLOAT SRV 被采样。
//   帧尾的反向迁移把每个目标留在初始状态，供下一帧使用。
//   缺失任何迁移，调试层都会报错。
//
// 每帧 draw call 数：2（G-buffer pass 一次 DrawIndexedInstanced 画立方体，
// 光照全屏三角形一次 DrawInstanced(3,1)）。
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
#include "DeferredMrtResources.h"

namespace demo {

class DeferredMrtDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time 驱动立方体旋转，与 depth_test 完全相同（--freeze-time 固定它）。
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitForGpu() 之后调用；这里只释放示例自己拥有的资源。
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    // 必须与 shaders/deferred_mrt_gbuffer.hlsl 里的 FrameData 一致：两个行主序 float4x4 矩阵，
    // 与其他示例一样上传给 HLSL 默认的列主序 cbuffer。
    struct FrameData {
        common::float4x4 mvp;
        common::float4x4 world;
    };
    static_assert(sizeof(FrameData) == 128, "FrameData must be 128 bytes (mvp + world)");

    static D3D12_RESOURCE_BARRIER TransitionBarrier(
        ID3D12Resource* resource,
        D3D12_RESOURCE_STATES stateBefore,
        D3D12_RESOURCE_STATES stateAfter) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = stateBefore;
        barrier.Transition.StateAfter = stateAfter;
        return barrier;
    }

    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        // ===================================================================
        // PASS 1：G-buffer —— 立方体 -> albedo SV_Target0 + normal SV_Target1 + 深度
        // ===================================================================
        const D3D12_CPU_DESCRIPTOR_HANDLE gbufferRtvs[DeferredMrtResources::kGbufferTargetCount] = {
            m_resources.AlbedoRtvHandle(),
            m_resources.NormalRtvHandle(),
        };
        const D3D12_CPU_DESCRIPTOR_HANDLE gbufferDsv = m_resources.DepthDsvHandle();
        cmdList->OMSetRenderTargets(DeferredMrtResources::kGbufferTargetCount, gbufferRtvs,
                                    FALSE, &gbufferDsv);

        // 清屏值必须与资源创建时的清屏值一致（albedo 背景和 +Z 法线让全屏光照 pass
        // 在任何像素上都有良好定义）。
        const float albedoClear[4] = {0.08f, 0.10f, 0.14f, 1.0f};
        const float normalClear[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        cmdList->ClearRenderTargetView(gbufferRtvs[0], albedoClear, 0, nullptr);
        cmdList->ClearRenderTargetView(gbufferRtvs[1], normalClear, 0, nullptr);
        cmdList->ClearDepthStencilView(gbufferDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        cmdList->SetGraphicsRootSignature(m_resources.GbufferRootSignature());
        cmdList->SetPipelineState(m_resources.GbufferPipelineState());

        // 与 depth_test 相同的相机 / 动画 / MVP 组装，所以冻结截图的光照半边
        // 显示与 d3d12_depth_test 相同的立方体姿态。
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        FrameData frame{};
        frame.mvp = common::Multiply(projection, common::Multiply(view, world));
        frame.world = world;

        // 场景 root constants b0：32 个 DWORD = 128 字节 = {mvp, world}。
        cmdList->SetGraphicsRoot32BitConstants(0, 32, &frame, 0);

        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(DeferredMrtResources::kCubeIndexCount, 1, 0, 0, 0);

        // 在一批里把三个 G-buffer 资源从写入目标迁到 SRV 源。
        const D3D12_RESOURCE_BARRIER toSrvBarriers[3] = {
            TransitionBarrier(m_resources.AlbedoTarget(),
                              D3D12_RESOURCE_STATE_RENDER_TARGET,
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            TransitionBarrier(m_resources.NormalTarget(),
                              D3D12_RESOURCE_STATE_RENDER_TARGET,
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            TransitionBarrier(m_resources.DepthBuffer(),
                              D3D12_RESOURCE_STATE_DEPTH_WRITE,
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        };
        cmdList->ResourceBarrier(3, toSrvBarriers);

        // ===================================================================
        // PASS 2：光照 —— G-buffer SRV + 深度 -> 后备缓冲
        // ===================================================================
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        const D3D12_RESOURCE_BARRIER toRenderTarget = TransitionBarrier(
            backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmdList->ResourceBarrier(1, &toRenderTarget);

        const D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv = m_context->RTV(slot);
        cmdList->OMSetRenderTargets(1, &backBufferRtv, FALSE, nullptr);
        cmdList->ClearRenderTargetView(backBufferRtv, common::kClearColor, 0, nullptr);

        cmdList->SetGraphicsRootSignature(m_resources.LightingRootSignature());
        cmdList->SetPipelineState(m_resources.LightingPipelineState());

        // 必须在绑定描述符表之前把 SRV 堆设到命令列表上。
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.GbufferSrvTableHandle());

        // 无顶点/索引缓冲：VSMain 用 SV_VertexID 0..2 构造全屏三角形。
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // 后备缓冲回到 PRESENT，供 EndFrame 里的交换链 Present。
        const D3D12_RESOURCE_BARRIER toPresent = TransitionBarrier(
            backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        cmdList->ResourceBarrier(1, &toPresent);

        // 把三个 G-buffer 迁移反向，使下一帧的 pass 1 能再次写入它们。
        // 在采样它们的 draw 之后提交，所以执行顺序是：
        // 写（pass 1）-> 读（pass 2）-> 写（下一帧）。
        const D3D12_RESOURCE_BARRIER toWriteBarriers[3] = {
            TransitionBarrier(m_resources.AlbedoTarget(),
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                              D3D12_RESOURCE_STATE_RENDER_TARGET),
            TransitionBarrier(m_resources.NormalTarget(),
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                              D3D12_RESOURCE_STATE_RENDER_TARGET),
            TransitionBarrier(m_resources.DepthBuffer(),
                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                              D3D12_RESOURCE_STATE_DEPTH_WRITE),
        };
        cmdList->ResourceBarrier(3, toWriteBarriers);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // 由 DemoRunner 所有
    DeferredMrtResources m_resources;
};

} // 命名空间 demo