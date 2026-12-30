// ---------------------------------------------------------------------------
// [Resource States] D3D12 示例 —— 逐帧录制完整的状态循环
//
// 一张离屏 R8G8B8A8_UNORM 纹理（「offscreen」）每帧走这条完全固定的序列，
// 每次迁移都是一个显式 ResourceBarrier，并记为
//   [STATE] offscreen: <from> -> <to>
// （每帧五行，顺序严格如下）：
//
//   1. RENDER_TARGET -> PIXEL_SHADER_RESOURCE
//        pass 1 把 depth_test 的旋转立方体渲染到 offscreen（带 D32_FLOAT DSV）。
//        Pass 2（「display 1」）把 offscreen 作为 t0 SRV 绑定，并把取反的颜色写到后备缓冲。
//   2. PIXEL_SHADER_RESOURCE -> COPY_SOURCE
//        CopyTextureRegion 把 offscreen -> copyTarget。copyTarget 永远保持 COPY_DEST
//        （从不被采样或渲染），所以不需要 barrier。
//   3. COPY_SOURCE -> UNORDERED_ACCESS
//        计算着色器通过 u0 原地给 offscreen 上色：rgb = rgb * 0.8 + (0.10, 0.04, 0)。
//        状态迁移之前、Dispatch 之后紧跟一个 D3D12 UAV barrier（不是 [STATE] 行）。
//   4. UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE
//        最终显示再次采样 offscreen（同一 display PSO）并覆盖后备缓冲；
//        因此抓取的冻结帧显示的是计算上色后的结果。
//   5. PIXEL_SHADER_RESOURCE -> RENDER_TARGET
//        把 offscreen 送回初始状态，供下一帧的 pass 1 使用。
//
// 后备缓冲在帧首迁 PRESENT -> RENDER_TARGET、帧尾迁 RENDER_TARGET -> PRESENT
// （标准做法，不计入 [STATE] offscreen 行）。深度缓冲全程保持 DEPTH_WRITE，
// copyTarget 全程保持 COPY_DEST。
//
// 每个 barrier 存在的原因：
//   D3D12 按资源跟踪资源状态；资源不能在其状态不允许的访问下被当作 RTV/DSV/UAV 写入
//   或被 CopyTextureRegion 读取。缺失任何迁移，调试层都会报错。
//   末尾的反向迁移闭合整个循环。
//
// 每帧 draw/dispatch 数：3 次 draw（场景立方体、display 1、最终 display）+ 1 次计算
// Dispatch(ceil(width/8), ceil(height/8), 1) + 1 次 CopyTextureRegion。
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
#include "ResourceStatesResources.h"

namespace demo {

class ResourceStatesDemo {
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
    struct SceneTransform {
        common::float4x4 mvp;
    };
    static_assert(sizeof(SceneTransform) == 64, "SceneTransform must be 64 bytes (one float4x4)");

    struct ComputeParams {
        std::uint32_t width;
        std::uint32_t height;
    };
    static_assert(sizeof(ComputeParams) == 8, "ComputeParams must be 8 bytes (width, height)");

    // [STATE] 日志行里用到的 D3D12_RESOURCE_STATES 名称。只列出本示例
    // 实际用到的状态；其他一律打印 UNKNOWN。
    static const char* StateName(D3D12_RESOURCE_STATES state) {
        switch (state) {
        case D3D12_RESOURCE_STATE_RENDER_TARGET: return "RENDER_TARGET";
        case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: return "PIXEL_SHADER_RESOURCE";
        case D3D12_RESOURCE_STATE_COPY_SOURCE: return "COPY_SOURCE";
        case D3D12_RESOURCE_STATE_COPY_DEST: return "COPY_DEST";
        case D3D12_RESOURCE_STATE_UNORDERED_ACCESS: return "UNORDERED_ACCESS";
        case D3D12_RESOURCE_STATE_DEPTH_WRITE: return "DEPTH_WRITE";
        case D3D12_RESOURCE_STATE_PRESENT: return "PRESENT";
        default: return "UNKNOWN";
        }
    }

    // 发出一个迁移 barrier，并按固定格式记录：
    //   [STATE] <resource>: <from> -> <to>
    static void Transition(ID3D12GraphicsCommandList* cmdList,
                           ID3D12Resource* resource,
                           const char* resourceName,
                           D3D12_RESOURCE_STATES stateBefore,
                           D3D12_RESOURCE_STATES stateAfter) {
        LOG_INFO("[STATE] %s: %s -> %s", resourceName,
                 StateName(stateBefore), StateName(stateAfter));
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = stateBefore;
        barrier.Transition.StateAfter = stateAfter;
        cmdList->ResourceBarrier(1, &barrier);
    }

    static void DrawDisplay(ID3D12GraphicsCommandList* cmdList,
                            const ResourceStatesResources& resources,
                            D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv,
                            ID3D12DescriptorHeap* srvUavHeap) {
        cmdList->OMSetRenderTargets(1, &backBufferRtv, FALSE, nullptr);
        cmdList->SetGraphicsRootSignature(resources.DisplayRootSignature());
        cmdList->SetPipelineState(resources.DisplayPipelineState());
        cmdList->SetDescriptorHeaps(1, &srvUavHeap);
        cmdList->SetGraphicsRootDescriptorTable(0, resources.OffscreenSrvTableHandle());
        // 无顶点/索引缓冲：VSMain 用 SV_VertexID 0..2 构造全屏三角形。
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);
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

        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        ID3D12Resource* offscreen = m_resources.OffscreenTexture();
        ID3D12Resource* copyTarget = m_resources.CopyTargetTexture();
        const D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv = m_context->RTV(slot);
        ID3D12DescriptorHeap* srvUavHeap = m_resources.SrvUavHeap();

        // 后备缓冲：整帧只做一次 PRESENT -> RENDER_TARGET（两次 display pass
        // 都画它；compute/copy 用的是独立资源，所以它可以一直保持 RENDER_TARGET）。
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = backBuffer;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            cmdList->ResourceBarrier(1, &barrier);
        }

        // ===================================================================
        // PASS 1：场景 -> 离屏纹理（RENDER_TARGET）+ 深度（DEPTH_WRITE）
        // ===================================================================
        const D3D12_CPU_DESCRIPTOR_HANDLE offscreenRtv = m_resources.OffscreenRtvHandle();
        const D3D12_CPU_DESCRIPTOR_HANDLE depthDsv = m_resources.DepthDsvHandle();
        cmdList->OMSetRenderTargets(1, &offscreenRtv, FALSE, &depthDsv);
        cmdList->ClearRenderTargetView(offscreenRtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(depthDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        cmdList->SetGraphicsRootSignature(m_resources.SceneRootSignature());
        cmdList->SetPipelineState(m_resources.ScenePipelineState());

        // 与 depth_test 相同的相机 / 动画 / MVP 组装，所以冻结截图与
        // d3d12_depth_test 的立方体姿态一致（在 display 取反/上色之前）。
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        SceneTransform transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        // 场景 root constants b0：16 个 DWORD = 64 字节 = {mvp}。
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &transform, 0);

        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(ResourceStatesResources::kCubeIndexCount, 1, 0, 0, 0);

        // ===================================================================
        // TRANSITION 1：RENDER_TARGET -> PIXEL_SHADER_RESOURCE，display pass 1
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmdList->ClearRenderTargetView(backBufferRtv, common::kClearColor, 0, nullptr);
        DrawDisplay(cmdList, m_resources, backBufferRtv, srvUavHeap);

        // ===================================================================
        // TRANSITION 2：PIXEL_SHADER_RESOURCE -> COPY_SOURCE，拷贝到第二张纹理
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);

        D3D12_TEXTURE_COPY_LOCATION srcLocation{};
        srcLocation.pResource = offscreen;
        srcLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLocation.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dstLocation{};
        dstLocation.pResource = copyTarget;
        dstLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLocation.SubresourceIndex = 0;
        // copyTarget 以 COPY_DEST 创建，之后从不用于其他用途，所以
        // 始终处于所需的目标状态（无需逐帧迁移）。
        cmdList->CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, nullptr);

        // ===================================================================
        // TRANSITION 3：COPY_SOURCE -> UNORDERED_ACCESS，计算原地给 offscreen 上色
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        ComputeParams computeParams{static_cast<std::uint32_t>(m_context->Width()),
                                    static_cast<std::uint32_t>(m_context->Height())};
        cmdList->SetComputeRootSignature(m_resources.ComputeRootSignature());
        cmdList->SetPipelineState(m_resources.ComputePipelineState());
        cmdList->SetDescriptorHeaps(1, &srvUavHeap);
        cmdList->SetComputeRoot32BitConstants(0, 2, &computeParams, 0);
        cmdList->SetComputeRootDescriptorTable(1, m_resources.OffscreenUavTableHandle());
        cmdList->Dispatch((m_context->Width() + 7) / 8, (m_context->Height() + 7) / 8, 1);

        // UAV barrier：让计算着色器对 u0 的写入对后续片段着色器
        // 读取可见。它不是状态迁移，所以不是 [STATE] 行；调试层会对
        // UAV 写入与紧随其后的 SRV 读取之间缺失的 UAV barrier 报错。
        {
            D3D12_RESOURCE_BARRIER uavBarrier{};
            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarrier.UAV.pResource = offscreen;
            cmdList->ResourceBarrier(1, &uavBarrier);
        }

        // ===================================================================
        // TRANSITION 4：UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE，最终显示
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        // 第二次 display pass 覆盖后备缓冲；抓取的帧显示上色后的
        // 结果，证明 UAV 写入确实发生、且迁移 4 让它可被采样。
        DrawDisplay(cmdList, m_resources, backBufferRtv, srvUavHeap);

        // ===================================================================
        // TRANSITION 5：PIXEL_SHADER_RESOURCE -> RENDER_TARGET，闭合循环
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);

        // 后备缓冲：RENDER_TARGET -> PRESENT，供 EndFrame 里的交换链 Present。
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = backBuffer;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            cmdList->ResourceBarrier(1, &barrier);
        }

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // 由 DemoRunner 所有
    ResourceStatesResources m_resources;
};

} // 命名空间 demo