// ---------------------------------------------------------------------------
// [Compute Shader] D3D12 示例 —— 逐帧录制（compute pass + present pass）
//
// 本文件也是 compute 路径的教程式讲解：根签名、描述符视图、屏障顺序，以及同一张纹理
// 在 UAV <-> SRV 之间交替的状态。（资源与两个根签名在 ComputeShaderResources.h；共享
// 着色器是 compute_plasma.hlsl；pass 2 复用未修改的 render_to_texture_present.hlsl。）
//
//
// 1. 根签名（每种管线各一个）
// 1. Root signatures (one per pipeline kind)
//   COMPUTE 根签名（ComputeRootSignature）：
//     param 0：b0 根常量，4 个 DWORD = 16 字节——ComputeParams { time, width, height, pad }
//              （SetComputeRoot32BitConstants(0, 4, &params, 0)；<-> Vulkan compute push constants 16B）
//     param 1：含一个 UAV（u0）的描述符表——gOutput RWTexture2D<float4>
//              （SetComputeRootDescriptorTable(1, UAV handle)；<-> Vulkan set 0 binding 0 STORAGE_IMAGE）
//     flags  ：NONE（compute 从不接触输入装配器，无静态采样器）
//   PRESENT 根签名（PresentRootSignature——同 render_to_texture）：
//     param 0：含一个 SRV（t0）的描述符表——同一张纹理，以采样图像视图呈现
//              （SetGraphicsRootDescriptorTable(0, SRV handle)；<-> Vulkan set 0 binding 0 SAMPLED_IMAGE）
//     静态采样器 s0：POINT 过滤 + CLAMP 寻址，PIXEL 阶段
//              （烘焙进根签名；<-> Vulkan set 0 binding 1 SAMPLER）
//     没有常量：present VS 用 SV_VertexID 构建全屏三角形，PS 只需要采样到的纹素。
//   两个 pass 都从一个 shader-visible CBV_SRV_UAV 堆（2 项）中取描述符：
//     [0] UAV（u0）—— compute 写入
//     [1] SRV（t0）—— present 读取
//   重置后的命令列表会忘记堆绑定，因此每帧在 BeginRecording 之后调用一次
//   SetDescriptorHeaps（两个根签名使用同一个堆；切换根签名不会解绑堆）。
//   A reset command list forgets its heap binding, so SetDescriptorHeaps is called once per frame
//   right after BeginRecording (both root signatures use the same heap; switching root signatures
//   does not unbind the heap).
// 2. 一帧中两个资源的状态（对应下方屏障顺序）
// ===========================================================================
//   帧开始：纹理 = UNORDERED_ACCESS，后台缓冲 = PRESENT。
// ===========================================================================
//   PASS 1 —— compute：填充 UAV 纹理
//     SetComputeRootSignature(compute) ; SetPipelineState(compute PSO)
//     SetComputeRoot32BitConstants(0, 4, params)   // time, width, height, padding（16 B）
//     SetComputeRootDescriptorTable(1, UAV handle) // u0
//     Dispatch(160, 90, 1)                         // 8x8 线程/组 = 恰好 1280x720
//       -> 纹理保持在 UNORDERED_ACCESS
//     Dispatch(160, 90, 1)                         // 8x8 threads/group = 1280x720 exactly
//   BARRIER A —— 纹理：UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE
//     pass 2 通过 SRV 采样纹理之前必需。compute shader 通过 UAV 写入：纹理处于
//     unordered-access 状态，不能作为 shader resource 读取，且 UAV 写入必须对只读视图
//     可见/有序。省略此屏障是经典的 compute->graphics bug：present pass 会采样到
//     过期或只写一半的纹素（debug layer 也会报告状态/ hazard 错误）。
//     shader resource, and the UAV writes must be made visible/ordered for a read-only view.
//   BARRIER B —— 后台缓冲：PRESENT -> RENDER_TARGET
//     swap chain 交回本帧后台缓冲时处于 PRESENT 状态（第 0 帧也如此）；
//     在能绑定为 present 渲染目标之前必须转为 RENDER_TARGET。
//   BARRIER B — back buffer: PRESENT -> RENDER_TARGET
//   PASS 2 —— present：把同一张纹理画到后台缓冲
//     OMSetRenderTargets(1, &backBufferRtv, FALSE, nullptr)  // 无深度附件
//     ClearRenderTargetView(backBufferRtv, kClearColor)
//     SetGraphicsRootSignature(present) ; SetPipelineState(present PSO)
//     SetGraphicsRootDescriptorTable(0, SRV handle)          // t0 -> 同一张纹理
//     IASetPrimitiveTopology(TRIANGLELIST) ; DrawInstanced(3, 1, 0, 0)
//       -> VS 用 SV_VertexID 0..2 构建全屏三角形；PS 用 s0 采样 t0。
//       -> 纹理以 PIXEL_SHADER_RESOURCE（SRV）读取，不写入。
//     IASetPrimitiveTopology(TRIANGLELIST) ; DrawInstanced(3, 1, 0, 0)
//   BARRIER C —— 后台缓冲：RENDER_TARGET -> PRESENT
//     回到 PRESENT，供 EndFrame -> Present 交回 swap chain。
//
//   BARRIER D —— 纹理：PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS
//     回到 UAV 状态，使下一帧 Dispatch 可以再次写入。在读取它的 present 绘制之后
//     发出，因此 GPU 执行顺序为：
//         写（dispatch）-> 读（present）-> 写（下一帧 dispatch）。
//   帧结束：纹理 = UNORDERED_ACCESS，后台缓冲 = PRESENT——与帧开始一致。
//     present draw that read it, so GPU execution order is:
// 为什么一张纹理可以同时作为 UAV 和 SRV：纹理对象是同一块 GPU 内存，但 SRV 和 UAV 是
// 它上面的两个不同视图/描述符，D3D12 禁止同一时刻同时以两种身份使用。每帧用转换屏障
// 交替资源状态，就是表达「compute 写、graphics 读」的方式。
// Why one texture can be both UAV and SRV: the texture object is the same GPU memory, but an
// 每帧工作：1 次 Dispatch(160, 90, 1) + 1 次 DrawInstanced(3, 1, 0, 0)。无顶点/索引缓冲。
// at the same instant. Alternating the resource state with a transition barrier per frame is how
// "compute writes it, graphics reads it" is expressed.
//
// Per-frame work: 1 Dispatch(160, 90, 1) + 1 DrawInstanced(3, 1, 0, 0). No vertex/index buffers.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>

#include "AppCommon.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ComputeShaderResources.h"

namespace demo {

class ComputeShaderDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    // info.time 驱动 plasma 动画（--freeze-time 为截图固定相位）。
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

        // 两个 pass 都从同一个 shader-visible 堆取描述符；重置后的命令列表会清除
        // 堆绑定，因此在使用任一根描述符表之前先在此设置一次。
        ID3D12DescriptorHeap* heaps[] = {m_resources.DescriptorHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);

        // ===================================================================
        // PASS 1：compute_plasma.hlsl 填充 RGBA8_UNORM UAV 纹理
        // ===================================================================
        ComputeShaderResources::ComputeParams params{};
        params.time = time;
        params.width = static_cast<float>(m_context->Width());
        params.height = static_cast<float>(m_context->Height());
        params.padding = 0.0f;

        cmdList->SetComputeRootSignature(m_resources.ComputeRootSignature());
        cmdList->SetPipelineState(m_resources.ComputePipelineState());
        // b0：4 个 DWORD = 16 字节（time, width, height, padding）。
        cmdList->SetComputeRoot32BitConstants(0, 4, &params, 0);
        // 根参数 1：UAV 描述符表（u0）。
        cmdList->SetComputeRootDescriptorTable(1, m_resources.UavTableHandle());
        // 8x8 线程/组 -> 160 x 90 组恰好覆盖 1280x720。
        cmdList->Dispatch(m_resources.DispatchGroupsX(), m_resources.DispatchGroupsY(), 1);

        // UAV 写 -> SRV 读：把纹理从 UNORDERED_ACCESS 转换到
        // PIXEL_SHADER_RESOURCE。这既改变布局/用途状态，也把 compute 写入
        // 排到 present pass 采样纹理之前。
        D3D12_RESOURCE_BARRIER textureBarrier{};
        textureBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        textureBarrier.Transition.pResource = m_resources.Texture();
        textureBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        textureBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        textureBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmdList->ResourceBarrier(1, &textureBarrier);

        // ===================================================================
        // PASS 2：把同一张纹理呈现到后台缓冲
        // （未修改的 render_to_texture_present.hlsl：SV_VertexID 全屏三角形 + POINT/CLAMP）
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
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr); // present has no depth attachment
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        cmdList->SetGraphicsRootSignature(m_resources.PresentRootSignature());
        cmdList->SetPipelineState(m_resources.PresentPipelineState());
        // 根参数 0：SRV 描述符表（t0），指向刚填充的纹理。
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.SrvTableHandle());

        // 无顶点/索引缓冲：VSMain 用 SV_VertexID 0..2 构建全屏三角形。
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // 后台缓冲回到 PRESENT，供 EndFrame 中 swap chain 的 Present 使用。
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // 纹理回到 UNORDERED_ACCESS，使下一帧 dispatch 可以再次写入。
        textureBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        textureBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cmdList->ResourceBarrier(1, &textureBarrier);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    ComputeShaderResources m_resources;
};

} // namespace demo