// ---------------------------------------------------------------------------
// [Shadow Map] D3D12 example — per-frame recording (two passes, 4 draws each)
//
// ShadowMapResources.h creates everything once (root signature, shadow map + DSV/SRV,
// scene depth buffer, geometry, shadow PSO + main PSO); this file records one frame:
//
//   PASS 1 — shadow pass: scene depth FROM THE LIGHT into the 1024x1024 shadow map
//     OMSetRenderTargets(0, nullptr, &shadowDsv)  (depth only, no color target)
//     ClearDepthStencilView(shadowDsv, DEPTH, 1.0) -> every texel starts at the far plane
//     SetPipelineState(shadow PSO), viewport = 1024x1024
//     for each object: root constants b0 = {viewProj, lightViewProj, world}; DrawIndexedInstanced
//     Barrier: shadow map DEPTH_WRITE -> PIXEL_SHADER_RESOURCE (the main pass will sample it)
//
//   PASS 2 — main pass: camera view, shadow map sampled with 3x3 PCF
//     Barrier: back buffer PRESENT -> RENDER_TARGET
//     OMSetRenderTargets(1, &rtv, &sceneDsv), clear color (black) + clear depth (1.0)
//     SetPipelineState(main PSO), viewport/scissor = window size
//     SetDescriptorHeaps(srvHeap) + SetGraphicsRootDescriptorTable(1, t0 = shadow map SRV)
//     for each object: root constants b0 = {viewProj, lightViewProj, world}; DrawIndexedInstanced
//     Barrier: back buffer RENDER_TARGET -> PRESENT
//     Barrier: shadow map PIXEL_SHADER_RESOURCE -> DEPTH_WRITE (ready for next frame's pass 1)
//
// Total: 8 indexed draws per frame (4 shadow + 4 main), 3 transitions on the shadow map
// (write->read, read->write) and the back buffer's usual PRESENT<->RENDER_TARGET pair.
//
// Both passes bind the SAME vertex/index buffers and the SAME root signature; only the PSO,
// the render target(s) and the viewport differ. The per-object world matrices are identical in
// both passes, so the depth stored in the shadow map is exactly the depth of what the camera sees.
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
        m_lightViewProj = LightViewProjection(); // constant for the whole run: the light rig never moves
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

        // ---- per-object world matrices (identical in the Vulkan twin) ----
        //   0 ground        : identity (vertices are already in world space)
        //   1 rotating cube : Translate(0, 1, 0) * RotateY(time * 0.8)  -> spins around Y on the ground
        //   2 pillar        : Translate(-2.4, 1.5, 0.4)
        //   3 low box       : Translate(2.4, 0.6, -1.4)
        const float angle = time * 0.8f;
        const common::float4x4 worlds[4] = {
            common::Identity(),
            common::Multiply(Translation(0.0f, 1.0f, 0.0f), common::RotateY(angle)),
            Translation(-2.4f, 1.5f, 0.4f),
            Translation(2.4f, 0.6f, -1.4f),
        };

        // ---- camera (identical in the Vulkan twin): a bit above and to the right of the scene ----
        const common::float4x4 view = common::LookAt(
            {4.5f, 4.5f, 6.5f}, {0.0f, 0.8f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 viewProj = common::Multiply(projection, view);

        // ===================================================================
        // PASS 1 — shadow pass: depth from the light into the shadow map
        // ===================================================================
        // The shadow map is in DEPTH_WRITE here (initial state, and the state the previous
        // frame's last barrier restored). Bind only its DSV and clear it to 1.0 (far).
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

        // A reset command list forgets the IA state: bind buffers + topology once per pass.
        const D3D12_VERTEX_BUFFER_VIEW vb = m_resources.VertexBufferView();
        const D3D12_INDEX_BUFFER_VIEW ib = m_resources.IndexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &vb);
        cmdList->IASetIndexBuffer(&ib);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const ShadowSceneData& scene = m_resources.Scene();
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            // 48 DWORDs = 192 bytes = { viewProj, lightViewProj, world } at root parameter 0 (b0).
            // The shadow VS reads lightViewProj and world (viewProj is simply unused here).
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            cmdList->SetGraphicsRoot32BitConstants(0, 48, &constants, 0);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            cmdList->DrawIndexedInstanced(object.indexCount, 1, object.firstIndex, 0, 0);
        }

        // The main pass samples the shadow map as t0: DEPTH_WRITE -> PIXEL_SHADER_RESOURCE.
        // This is the barrier that switches the resource from "depth attachment" to "shader input".
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = m_resources.ShadowMap();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmdList->ResourceBarrier(1, &barrier);

        // ===================================================================
        // PASS 2 — main pass: camera view, shadow map sampled with 3x3 PCF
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
        // Color target + camera depth buffer (the depth_test setup: D32_FLOAT, cleared to 1.0).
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

        // The SRV heap must be set BEFORE the descriptor table, otherwise the debug layer reports
        // an invalid descriptor handle. Root parameter 1 is the t0 descriptor table; s0 is the
        // static comparison sampler baked into the root signature (no bind call needed).
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(1, m_resources.ShadowSrvTableHandle());

        // The reset in BeginRecording forgot them; bind buffers + topology again for this pass.
        cmdList->IASetVertexBuffers(0, 1, &vb);
        cmdList->IASetIndexBuffer(&ib);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // Same 4 objects, same world matrices, same constants as the shadow pass — now with the
        // camera viewProj, and the PS compares each fragment's light-space depth against the map.
        for (int objectIndex = 0; objectIndex < 4; ++objectIndex) {
            const ShadowMapResources::ShadowConstants constants{
                viewProj, m_lightViewProj, worlds[objectIndex]};
            cmdList->SetGraphicsRoot32BitConstants(0, 48, &constants, 0);
            const ShadowObjectRange& object = scene.objects[objectIndex];
            cmdList->DrawIndexedInstanced(object.indexCount, 1, object.firstIndex, 0, 0);
        }

        // Back buffer goes back to PRESENT for the swap-chain Present inside EndFrame.
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // Shadow map goes back to DEPTH_WRITE so the next frame's pass 1 can render depth into it.
        // Issued after the main draws that read it: execution order is write -> read -> write.
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        cmdList->ResourceBarrier(1, &barrier);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    ShadowMapResources m_resources;
    common::float4x4 m_lightViewProj{};  // lightViewProj = Orthographic * LookAt, fixed for the whole run
};

} // namespace demo