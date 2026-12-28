// ---------------------------------------------------------------------------
// [Render To Texture] D3D12 example — per-frame recording (two passes)
//
// RenderToTextureResources.h creates everything once (two root signatures, two PSOs, offscreen
// RGBA8 color + D32 depth + RTV/DSV/SRV, cube buffers); this file records the two passes:
//
//   PASS 1 — scene -> offscreen texture
//     bind offscreen RTV + DSV, clear both, bind the scene root signature / PSO, upload the same
//     mvp as depth_test as 64 bytes of b0 root constants, draw the indexed cube.
//     Barrier: offscreen color RENDER_TARGET -> PIXEL_SHADER_RESOURCE.
//
//   PASS 2 — offscreen texture -> back buffer
//     Barrier: back buffer PRESENT -> RENDER_TARGET.
//     bind back-buffer RTV only (pDSV = nullptr: the present pass needs no depth), clear it,
//     bind the present root signature / PSO, bind the SRV descriptor table, draw the fullscreen
//     triangle (DrawInstanced(3, 1, 0, 0), no vertex buffer).
//     Barrier: back buffer RENDER_TARGET -> PRESENT.
//     Barrier: offscreen color PIXEL_SHADER_RESOURCE -> RENDER_TARGET (ready for next frame's pass 1).
//
// Why each barrier exists:
//   A D3D12 resource cannot be both an RTV write target and an SRV read source at the same time.
//   The offscreen texture starts a frame in RENDER_TARGET (pass 1 writes it), must move to
//   PIXEL_SHADER_RESOURCE before pass 2 samples it, and must move back to RENDER_TARGET before the
//   next frame's pass 1 writes it again. Omitting either transition is a resource-state bug that
//   the debug layer reports and that GPUs may honor incorrectly.
//   The back buffer follows the standard swap-chain rule: PRESENT when the frame begins (the
//   swap chain handed it back after Present), RENDER_TARGET while pass 2 draws into it, PRESENT
//   again when EndFrame -> Present is called. The PRESENT -> RENDER_TARGET transition is needed
//   on every frame including the first one (swap-chain buffers start out in PRESENT state).
//   The offscreen depth buffer never changes usage (only ever a DSV), so it stays in DEPTH_WRITE
//   and needs no barrier at all.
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

    // info.time drives the cube rotation exactly like depth_test (--freeze-time pins it).
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitForGpu(); only the demo-owned resources are released here.
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // Both render targets (offscreen texture and back buffer) are the full 1280x720 window,
        // so one viewport + scissor rect serves both passes on this command list.
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        // ===================================================================
        // PASS 1: draw the cube into the offscreen RGBA8 texture (+ offscreen D32 depth)
        // ===================================================================
        const D3D12_CPU_DESCRIPTOR_HANDLE offscreenRtv = m_resources.OffscreenRtvHandle();
        const D3D12_CPU_DESCRIPTOR_HANDLE offscreenDsv = m_resources.OffscreenDsvHandle();
        cmdList->OMSetRenderTargets(1, &offscreenRtv, FALSE, &offscreenDsv);
        cmdList->ClearRenderTargetView(offscreenRtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(offscreenDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        // A reset command list forgets root signature, PSO and descriptor heaps: bind per pass.
        cmdList->SetGraphicsRootSignature(m_resources.SceneRootSignature());
        cmdList->SetPipelineState(m_resources.ScenePipelineState());

        // Same camera / animation / MVP assembly as depth_test, so a frozen screenshot of this
        // demo shows the same cube pose as d3d12_depth_test, only with the extra face bands.
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));

        // Scene root constants b0: 16 DWORDs = 64 bytes (same as depth_test).
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(RenderToTextureResources::kCubeIndexCount, 1, 0, 0, 0);

        // The offscreen texture was just written as a render target; pass 2 will sample it as an
        // SRV, so transition RENDER_TARGET -> PIXEL_SHADER_RESOURCE.
        D3D12_RESOURCE_BARRIER offscreenBarrier{};
        offscreenBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        offscreenBarrier.Transition.pResource = m_resources.OffscreenColor();
        offscreenBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        offscreenBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        offscreenBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmdList->ResourceBarrier(1, &offscreenBarrier);

        // ===================================================================
        // PASS 2: present the offscreen texture to the back buffer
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
        // No depth attachment for the present pass: pass pDSV = nullptr and the PSO has depth off.
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);

        cmdList->SetGraphicsRootSignature(m_resources.PresentRootSignature());
        cmdList->SetPipelineState(m_resources.PresentPipelineState());

        // The SRV heap must be set on the command list BEFORE binding the descriptor table,
        // otherwise the debug layer reports an invalid descriptor handle.
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.OffscreenSrvTableHandle());

        // No vertex/index buffer: VSMain turns SV_VertexID 0..2 into a fullscreen triangle.
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // Back buffer goes back to PRESENT for the swap-chain Present in EndFrame.
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // Offscreen texture goes back to RENDER_TARGET so the next frame's pass 1 can draw into it
        // again. This barrier is issued after the present draw that read it, so execution order
        // is: write (pass 1) -> read (pass 2) -> write (next frame).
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