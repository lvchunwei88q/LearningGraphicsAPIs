// ---------------------------------------------------------------------------
// [阴影贴图] D3D12 示例 —— 每帧录制（两个 pass，每个 pass 4 次 draw）
//
// ShadowMapResources.h 一次性创建所有对象（root signature、阴影贴图 + DSV/SRV、
// 场景深度缓冲、几何、阴影 PSO + 主 PSO）；本文件负责录制一帧：
//
//   PASS 1 —— 阴影 pass：从光源渲染场景深度到 1024x1024 阴影贴图
//     OMSetRenderTargets(0, nullptr, &shadowDsv)  （仅深度，无颜色目标）
//     ClearDepthStencilView(shadowDsv, DEPTH, 1.0) -> 每个 texel 从远平面开始
//     SetPipelineState(阴影 PSO)，viewport = 1024x1024
//     对每个物体：root constants b0 = {viewProj, lightViewProj, world}；DrawIndexedInstanced
//     Barrier：阴影贴图 DEPTH_WRITE -> PIXEL_SHADER_RESOURCE（主 pass 要采样它）
//
//   PASS 2 —— 主 pass：相机视角，阴影贴图用 3x3 PCF 采样
//     Barrier：后备缓冲 PRESENT -> RENDER_TARGET
//     OMSetRenderTargets(1, &rtv, &sceneDsv)，清屏颜色（黑）+ 清屏深度（1.0）
//     SetPipelineState(主 PSO)，viewport/scissor = 窗口尺寸
//     SetDescriptorHeaps(srvHeap) + SetGraphicsRootDescriptorTable(1, t0 = 阴影贴图 SRV)
//     对每个物体：root constants b0 = {viewProj, lightViewProj, world}；DrawIndexedInstanced
//     Barrier：后备缓冲 RENDER_TARGET -> PRESENT
//     Barrier：阴影贴图 PIXEL_SHADER_RESOURCE -> DEPTH_WRITE（为下一帧的 pass 1 做准备）
//
// 合计：每帧 8 次索引绘制（4 阴影 + 4 主 pass）；阴影贴图在写->读、读->写之间切换，
// 再加上后备缓冲惯常的 PRESENT<->RENDER_TARGET 一对切换。
//
// 两个 pass 绑定相同的顶点/索引缓冲和相同的 root signature；只有 PSO、
// 渲染目标和 viewport 不同。每个物体的 world 矩阵在两个 pass 中完全一致，
// 所以阴影贴图里存的深度就是相机看到的东西的深度。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <cstdint>

#include "AppCommon.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShadowMapResources.h"

namespace demo {

class ShadowMapDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        m_lightViewProj = LightViewProjection(); // 整个运行期不变：光源参数从不移动
    }

    // 与 depth_test 一样，info.time 驱动立方体旋转（--freeze-time 可固定它）。
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // DemoRunner 在 WaitForGpu() 之后调用；这里只释放 demo 自己创建的资源。
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // ---- 每个物体的 world 矩阵（与 Vulkan 孪生实现完全一致） ----
        //   0 ground        : 单位矩阵（顶点本身就在世界空间）
        //   1 rotating cube : Translate(0, 1, 0) * RotateY(time * 0.8)  -> 在地面上方绕 Y 轴旋转
        //   2 pillar        : Translate(-2.4, 1.5, 0.4)
        //   3 low box       : Translate(2.4, 0.6, -1.4)
        const float angle = time * 0.8f;
        const common::float4x4 worlds[4] = {
            common::Identity(),
            common::Multiply(Translation(0.0f, 1.0f, 0.0f), common::RotateY(angle)),
            Translation(-2.4f, 1.5f, 0.4f),
            Translation(2.4f, 0.6f, -1.4f),
        };

        // ---- 相机（与 Vulkan 孪生实现完全一致）：位于场景右上方一点 ----
        const common::float4x4 view = common::LookAt(
            {4.5f, 4.5f, 6.5f}, {0.0f, 0.8f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 viewProj = common::Multiply(projection, view);

        // ===================================================================
        // PASS 1 —— 阴影 pass：从光源把深度渲染进阴影贴图
        // ===================================================================
        // 此时阴影贴图处于 DEPTH_WRITE（初始状态，也是上一帧最后一次 barrier 恢复的状态）。
        // 只绑定它的 DSV 并清屏为 1.0（最远）。
        const D3D12_CPU_DESCRIPTOR_HANDLE shadowDsv = m_resources.ShadowDsvHandle();
        cmdList->OMSetRenderTargets(0, nullptr, FALSE, &shadowDsv);
        cmdList->ClearDepthStencilView(shadowDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        const D3D12_VIEWPORT shadowViewport{0.0f, 0.0f, static_cast<float>(kShadowMapSize),
                                            static_cast<float>(kShadowMapSize), 0.0f, 1.0f};
        const D3D12_RECT shadowScissor{0, 0, static_cast<LONG>(kShadowMapSize),
                                       static_cast<LONG>(kShadowMapSize)};
        cmdList->RSSetViewports(1, &shadowViewport);
        cmdList->RSSetScissorRects(1, &shadowScissor);

        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.ShadowPipelineState());

        // 重置后的命令列表会忘掉 IA 状态：每个 pass 都要重新绑定缓冲和拓扑。
        const D3D12_VERTEX_BUFFER_VIEW vb = m_resources.VertexBufferView();
        const D3D12_INDEX_BUFFER_VIEW ib = m_resources.IndexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &vb);
        cmdList->IASetIndexBuffer(&ib);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const ShadowSceneData& scene = m_resources.Scene();
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            // 48 个 DWORD = 192 字节 = root 参数 0（b0）处的 { viewProj, lightViewProj, world }。
            // 阴影 VS 只读 lightViewProj 和 world（这里的 viewProj 只是没用到）。
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            cmdList->SetGraphicsRoot32BitConstants(0, 48, &constants, 0);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            cmdList->DrawIndexedInstanced(object.indexCount, 1, object.firstIndex, 0, 0);
        }

        // 主 pass 要把阴影贴图当作 t0 采样：DEPTH_WRITE -> PIXEL_SHADER_RESOURCE。
        // 这个 barrier 把资源从「深度附件」切换为「shader 输入」。
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = m_resources.ShadowMap();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmdList->ResourceBarrier(1, &barrier);

        // ===================================================================
        // PASS 2 —— 主 pass：相机视角，阴影贴图用 3x3 PCF 采样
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
        const D3D12_CPU_DESCRIPTOR_HANDLE sceneDsv = m_resources.SceneDsvHandle();
        // 颜色目标 + 相机深度缓冲（与 depth_test 相同：D32_FLOAT，清屏为 1.0）。
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, &sceneDsv);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(sceneDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.MainPipelineState());

        // 必须先 SetDescriptorHeaps 再设描述符表，否则调试层会报无效的描述符句柄。
        // root 参数 1 是 t0 描述符表；s0 是烘焙进 root signature 的静态比较采样器
        // （不需要绑定调用）。
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(1, m_resources.ShadowSrvTableHandle());

        // BeginRecording 里的重置把它们忘了；这个 pass 再绑一次缓冲和拓扑。
        cmdList->IASetVertexBuffers(0, 1, &vb);
        cmdList->IASetIndexBuffer(&ib);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // 同样的 4 个物体、同样的 world 矩阵、同样的常量 —— 现在换成相机 viewProj，
        // PS 把每个片元的光源空间深度与阴影贴图比较。
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            cmdList->SetGraphicsRoot32BitConstants(0, 48, &constants, 0);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            cmdList->DrawIndexedInstanced(object.indexCount, 1, object.firstIndex, 0, 0);
        }

        // 后备缓冲切回 PRESENT，供 EndFrame 里的交换链 Present 使用。
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // 阴影贴图切回 DEPTH_WRITE，下一帧的 pass 1 才能往里渲染深度。
        // 放在读取它的主 pass 绘制之后：执行顺序是写 -> 读 -> 写。
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        cmdList->ResourceBarrier(1, &barrier);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // 由 DemoRunner 持有
    ShadowMapResources m_resources;
    common::float4x4 m_lightViewProj{};  // lightViewProj = Orthographic * LookAt，整个运行期固定
};

} // namespace demo