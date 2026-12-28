// ---------------------------------------------------------------------------
// [纹理采样] D3D12 示例 —— 逐帧录制
//
// TextureSamplingResources.h 一次性创建所有内容（根签名、PSO、深度目标、顶点/
// 索引缓冲、64x64 程序纹理、staging 上传和 SRV）；本文件只做每帧重复的工作：
// 计算 MVP、绑定根常量 + SRV 描述符表、绑定立方体缓冲并发起索引绘制。
//
// 逐帧绑定顺序（D3D12 <-> Vulkan）：
//   SetGraphicsRootSignature                     <-> vkCmdBindPipeline + layout（每个命令缓冲一次）
//   SetPipelineState                             <-> vkCmdBindPipeline
//   SetGraphicsRoot32BitConstants(0, 16, mvp)    <-> vkCmdPushConstants（64 字节，VERTEX，偏移 0）
//   SetDescriptorHeaps + SetGraphicsRootDescriptorTable(1, srv) <-> vkCmdBindDescriptorSets(set 0)
//   IASetVertexBuffers / IASetIndexBuffer        <-> vkCmdBindVertexBuffers / vkCmdBindIndexBuffer
//   DrawIndexedInstanced(36, 1, 0, 0, 0)         <-> vkCmdDrawIndexed(36, 1, 0, 0, 0)
// 采样器 s0 在 D3D12 中是根签名里的静态采样器，因此这里没有绑定调用；Vulkan 在更新
// descriptor set 时把 VkSampler 写入 descriptor set 0 binding 1。
//
// 动画与相机与 depth_test 一致（world = RotateY(time * 0.8) * RotateX(time * 0.48)，
// LookAt({2.6, 2.0, 3.4}) 和 Perspective(0.9 rad, aspect, 0.1, 100)），因此使用 --freeze-time 时
// 两个示例显示同一姿态的同一立方体 —— 唯一区别是顶点色与纹理。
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
#include "TextureSamplingResources.h"

namespace demo {

class TextureSamplingDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time 驱动立方体旋转（截图时由 --freeze-time 固定为某个值）。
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
        // 静态采样器 s0 位于根签名内部，因此不需要采样器绑定。
        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.PipelineState());

        // 与 depth_test 相同的 MVP 组装方式：列向量顺序 P * (V * W)，作为 64 个原始字节上传。
        // HLSL 默认列主序布局会转置读取，并配合 mul(pos, mvp) 使用。
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));

        // 根常量 b0（根参数 0），16 个 DWORD = 64 字节；每帧更新。
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        // SRV 描述符表（根参数 1）：必须先在命令列表上设置描述符堆，再绑定描述符表，
        // 否则 debug layer 会报无效的描述符句柄。
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(1, m_resources.SrvTableHandle());

        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(TextureSamplingResources::kCubeIndexCount, 1, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    TextureSamplingResources m_resources;
};

} // namespace demo