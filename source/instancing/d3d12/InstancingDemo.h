// ---------------------------------------------------------------------------
// [实例化] D3D12 示例 —— 逐帧录制
//
// InstancingResources.h 一次性创建所有内容（根签名、PSO、深度目标、8 顶点立方体、
// 36 索引缓冲以及由固定种子 xorshift32 生成的 125 条实例缓冲）；本文件只做
// 很少的逐帧工作：
//   * 构造一个 128 字节 SceneConstants 块：固定的 viewProj + fieldRotation = RotateY(time * 0.25)。
//     125 个实例矩阵在 Init 后不再重新计算或上传。
//   * 重置/绑定/录制恰好一次索引实例化绘制：
//       DrawIndexedInstanced(36, 125, 0, 0, 0)  -> 每帧绘制调用数：1
//     输入装配器为 36 个索引 x 125 个实例运行顶点着色器，每个实例推进实例缓冲一次
//     （InstanceDataStepRate = 1）。
//
// 逐帧绑定顺序（D3D12 <-> Vulkan）：
//   SetGraphicsRootSignature                              <-> vkCmdBindPipeline
//   SetRoot32BitConstants(0, 32, scene) / 128 字节        <-> vkCmdPushConstants(128 字节, VERTEX, 偏移 0)
//   IASetVertexBuffers(0, 2, {cubeView, instanceView})    <-> vkCmdBindVertexBuffers(0, 2, {vb, instances}, {0, 0})
//   IASetIndexBuffer                                      <-> vkCmdBindIndexBuffer
//   DrawIndexedInstanced(36, 125, 0, 0, 0)                <-> vkCmdDrawIndexed(36, 125, 0, 0, 0)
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
#include "InstancingResources.h"
#include "Log.h"

namespace demo {

class InstancingDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        // viewProj 整个运行期间固定不变；只有 fieldRotation 每帧变化。
        m_scene = InstancingResources::MakeBaseSceneConstants(context.Width(), context.Height());
    }

    // info.time 驱动整个立方体场的旋转（--freeze-time 可固定它以便复现截图）。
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

        // 重置后的命令列表会忘记根签名和 PSO；每帧都要重新绑定两者。
        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.PipelineState());

        // 场景的每帧 CPU 工作：128 字节常量块中的一个 RotateY 矩阵。
        // 125 个实例矩阵在启动时生成一次，之后一直保存在 upload 堆实例缓冲中，不再改动
        // （每帧逐实例 CPU 开销为零）。
        InstancingResources::SceneConstants scene = m_scene;
        scene.fieldRotation = common::RotateY(time * InstancingResources::kFieldSpinSpeed);
        cmdList->SetGraphicsRoot32BitConstants(0, 32, &scene, 0);

        // 两个顶点缓冲：槽 0 = 8 个立方体角点（逐顶点），槽 1 = 125 个实例
        // （逐实例，step rate 1，在输入布局中声明）。
        const D3D12_VERTEX_BUFFER_VIEW vertexBuffers[2] = {
            m_resources.VertexBufferView(),
            m_resources.InstanceBufferView(),
        };
        cmdList->IASetVertexBuffers(0, 2, vertexBuffers);
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // 本示例的全部要点：所有 125 个立方体只用一次绘制调用。
        // DrawIndexedInstanced(IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation)
        cmdList->DrawIndexedInstanced(InstancingResources::kCubeIndexCount,
                                      InstancingResources::kInstanceCount, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    InstancingResources m_resources;
    InstancingResources::SceneConstants m_scene{};
};

} // namespace demo