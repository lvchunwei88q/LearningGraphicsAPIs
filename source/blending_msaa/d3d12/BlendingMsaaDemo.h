// ---------------------------------------------------------------------------
// [Blending + MSAA] D3D12 example — per-frame recording
//
// BlendingMsaaResources.h creates everything once (root signature, 4x MSAA color/depth targets +
// TEXTURE2DMS views, cube/quad buffers, opaque + transparent PSOs). This file records one frame:
//
//   PASS 1 — opaque scene into the 4x MSAA targets
//     OMSetRenderTargets(1, &msaaRtv, FALSE, &msaaDsv)
//     ClearRenderTargetView(msaaRtv, kClearColor) ; ClearDepthStencilView(msaaDsv, 1.0)
//     PSO = opaque (blend OFF, depth LESS + write ALL, cull BACK)
//     root constants b0 = mvpCube = P * V * RotateY(t*0.8) * RotateX(t*0.48)
//     IASetVertexBuffers(cube, VertexPCA 28B) + IASetIndexBuffer(uint16)
//     DrawIndexedInstanced(36, 1, 0, 0, 0)       -> 12 triangles, the depth_test cube scaled 0.9
//
//   PASS 2 — transparent quads into the SAME MSAA targets, AFTER all opaque geometry
//     PSO = transparent (blend SRC_ALPHA/INV_SRC_ALPHA + ADD, depth LESS + write ZERO, cull NONE)
//     root constants b0 = mvpQuads = P * V        (quad vertices are already world-space)
//     IASetVertexBuffers(quads)                   (no index buffer)
//     DrawInstanced(30, 1, 0, 0)                  -> 5 quads * 2 triangles, fixed far->near order
//
//   RESOLVE — turn the 4x MSAA color target into the single-sampled back buffer
//     BARRIER 1: MSAA color   RENDER_TARGET  -> RESOLVE_SOURCE
//     BARRIER 2: back buffer  PRESENT        -> RESOLVE_DEST
//     ResolveSubresource(backBuffer, 0, msaaColor, 0, R8G8B8A8_UNORM)   // averages 4 samples/pixel
//     BARRIER 3: back buffer  RESOLVE_DEST   -> PRESENT
//     BARRIER 4: MSAA color   RESOLVE_SOURCE -> RENDER_TARGET           // ready for next frame
//     (MSAA depth needs no barrier: it stays in DEPTH_WRITE for its whole life.)
//   EndFrame -> Present.
//
// Why each barrier is needed:
//   * The MSAA color target is written as a render target during the two draws. D3D12 must know
//     that its next use is as the SOURCE of a resolve, hence RENDER_TARGET -> RESOLVE_SOURCE;
//     after the resolve it returns to RENDER_TARGET for the next frame's clear/draws.
//   * The swap-chain back buffer arrives in PRESENT state; ResolveSubresource writes it as
//     RESOLVE_DEST, and Present requires it back in PRESENT. Without these two transitions the
//     debug layer reports a state mismatch and the resolve/Present is invalid.
//   * D3D12 does NOT resolve MSAA automatically on Present (unlike some older implicit paths),
//     and the swap chain's back buffer cannot be multisampled — so ResolveSubresource is mandatory.
//
// Optional toggles (not implemented as CLI flags; this example always runs 4x MSAA + blending):
//   * disable blending: the opaque PSO already uses BlendEnable = FALSE; setting BlendEnable =
//     FALSE on the transparent PSO makes the quads overwrite each other in draw order (nearest
//     last) and look opaque.
//   * disable MSAA: set BlendingMsaaResources::kSampleCount = 1, change the two resources'
//     SampleDesc and both PSOs' SampleDesc to {1, 0}, change the RTV/DSV views from TEXTURE2DMS
//     to TEXTURE2D, then skip the resolve: render straight into the back-buffer RTV after a
//     PRESENT -> RENDER_TARGET barrier (and RENDER_TARGET -> PRESENT afterwards).
//
// Per-frame work: 1 indexed draw (36 indices) + 1 non-indexed draw (30 vertices) + 1 resolve.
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

    // info.time drives the opaque cube rotation (--freeze-time pins the phase for screenshots).
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitForGpu(); releases demo-owned GPU resources.
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // Per-frame matrices. Same camera as depth_test; the cube spins around Y and tilts around
        // X (angles derived from time so the animation is frame-rate independent), while the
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
        // MSAA render pass: bind the 4x color RTV + 4x depth DSV, clear both, draw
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

        // -------- PASS 1: opaque cube (blending OFF, depth test LESS + write ALL) --------
        // Drawn first so the color and depth buffer contain the full opaque scene before any
        // transparent fragment is blended (see the explanation in BlendingMsaaResources.h).
        cmdList->SetPipelineState(m_resources.OpaquePipelineState());
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvpCube, 0); // b0: 64-byte mvp
        const D3D12_VERTEX_BUFFER_VIEW cubeVbv = m_resources.CubeVertexBufferView();
        const D3D12_INDEX_BUFFER_VIEW cubeIbv = m_resources.CubeIndexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &cubeVbv);
        cmdList->IASetIndexBuffer(&cubeIbv);
        cmdList->DrawIndexedInstanced(BlendingMsaaResources::kCubeIndexCount, 1, 0, 0, 0);

        // -------- PASS 2: transparent quads (blend SRC_ALPHA/INV_SRC_ALPHA, depth write OFF) --------
        // Swapping only the PSO changes the fixed-function state: the shader pair and input layout
        // stay identical. The quads are already world-space, so the b0 mvp is just P*V.
        cmdList->SetPipelineState(m_resources.TransparentPipelineState());
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvpQuads, 0);
        const D3D12_VERTEX_BUFFER_VIEW quadVbv = m_resources.QuadVertexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &quadVbv);
        // No index buffer: 30 vertices = 5 quads * 2 triangles, stored and drawn far -> near.
        cmdList->DrawInstanced(BlendingMsaaResources::kQuadVertexCount, 1, 0, 0);

        // ===================================================================
        // Resolve 4x MSAA color -> single-sampled back buffer, with explicit barriers
        // ===================================================================
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

        // BARRIER 1: MSAA color leaves the render-target state and becomes resolve source.
        barrier.Transition.pResource = m_resources.MsaaColor();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        cmdList->ResourceBarrier(1, &barrier);

        // BARRIER 2: swap-chain back buffer becomes the resolve destination.
        barrier.Transition.pResource = backBuffer;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        cmdList->ResourceBarrier(1, &barrier);

        // ResolveSubresource averages the 4 samples of every pixel into the single-sampled back
        // buffer. Format = R8G8B8A8_UNORM matches both resources; subresource 0 = mip 0 / array 0.
        cmdList->ResolveSubresource(backBuffer, 0, m_resources.MsaaColor(), 0,
                                    BlendingMsaaResources::kMsaaColorFormat);

        // BARRIER 3: back buffer back to PRESENT for EndFrame -> Present.
        barrier.Transition.pResource = backBuffer;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &barrier);

        // BARRIER 4: MSAA color back to RENDER_TARGET for the next frame's clear + draws.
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