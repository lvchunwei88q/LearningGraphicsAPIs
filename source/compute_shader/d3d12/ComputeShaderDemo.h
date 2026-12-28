// ---------------------------------------------------------------------------
// [Compute Shader] D3D12 example — per-frame recording (compute pass + present pass)
//
// This file is also the tutorial walkthrough for the compute path: root signatures, descriptor
// views, barrier order and the UAV <-> SRV state alternation of ONE texture. (Resources and both
// root signatures live in ComputeShaderResources.h; the shared shader is compute_plasma.hlsl;
// pass 2 reuses render_to_texture_present.hlsl unchanged.)
//
// ===========================================================================
// 1. Root signatures (one per pipeline kind)
// ===========================================================================
//   COMPUTE root signature (ComputeRootSignature):
//     param 0 : b0 root constants, 4 DWORDs = 16 bytes — ComputeParams { time, width, height, pad }
//               (SetComputeRoot32BitConstants(0, 4, &params, 0); <-> Vulkan compute push constants 16B)
//     param 1 : descriptor table with one UAV (u0) — gOutput RWTexture2D<float4>
//               (SetComputeRootDescriptorTable(1, UAV handle); <-> Vulkan set 0 binding 0 STORAGE_IMAGE)
//     flags   : NONE (compute never touches the input assembler, no static samplers)
//   PRESENT root signature (PresentRootSignature — same as render_to_texture):
//     param 0 : descriptor table with one SRV (t0) — the SAME texture, viewed as sampled image
//               (SetGraphicsRootDescriptorTable(0, SRV handle); <-> Vulkan set 0 binding 0 SAMPLED_IMAGE)
//     static sampler s0 : POINT filtering + CLAMP addressing, PIXEL stage
//               (baked into the root signature; <-> Vulkan set 0 binding 1 SAMPLER)
//     no constants: the present VS builds the fullscreen triangle from SV_VertexID and the PS
//     needs only the sampled texel.
//   Both passes draw descriptors from ONE shader-visible CBV_SRV_UAV heap (2 entries):
//     [0] UAV (u0)  — written by compute
//     [1] SRV (t0)  — read by present
//   A reset command list forgets its heap binding, so SetDescriptorHeaps is called once per frame
//   right after BeginRecording (both root signatures use the same heap; switching root signatures
//   does not unbind the heap).
//
// ===========================================================================
// 2. State of the two resources over one frame (the barrier order below)
// ===========================================================================
//   Start of frame:  texture = UNORDERED_ACCESS, back buffer = PRESENT.
//
//   PASS 1 — compute: fill the UAV texture
//     SetComputeRootSignature(compute) ; SetPipelineState(compute PSO)
//     SetComputeRoot32BitConstants(0, 4, params)   // time, width, height, padding (16 B)
//     SetComputeRootDescriptorTable(1, UAV handle) // u0
//     Dispatch(160, 90, 1)                         // 8x8 threads/group = 1280x720 exactly
//       -> texture stays in UNORDERED_ACCESS
//
//   BARRIER A — texture: UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE
//     REQUIRED before pass 2 samples the texture through the SRV. The compute shader wrote
//     through a UAV: the texture is in the unordered-access state, which is not readable as a
//     shader resource, and the UAV writes must be made visible/ordered for a read-only view.
//     Skipping this barrier is the classic compute->graphics bug: the present pass would sample
//     stale or partially written texels (and the debug layer reports a state/hazard error).
//
//   BARRIER B — back buffer: PRESENT -> RENDER_TARGET
//     The swap chain hands the frame's back buffer back in PRESENT state (also on frame 0);
//     it must be RENDER_TARGET before it can be bound as the present render target.
//
//   PASS 2 — present: draw the same texture to the back buffer
//     OMSetRenderTargets(1, &backBufferRtv, FALSE, nullptr)  // no depth attachment
//     ClearRenderTargetView(backBufferRtv, kClearColor)
//     SetGraphicsRootSignature(present) ; SetPipelineState(present PSO)
//     SetGraphicsRootDescriptorTable(0, SRV handle)          // t0 -> same texture
//     IASetPrimitiveTopology(TRIANGLELIST) ; DrawInstanced(3, 1, 0, 0)
//       -> VS builds the fullscreen triangle from SV_VertexID 0..2; PS samples t0 with s0.
//       -> texture is read as PIXEL_SHADER_RESOURCE (SRV), not written.
//
//   BARRIER C — back buffer: RENDER_TARGET -> PRESENT
//     Back to PRESENT so EndFrame -> Present can hand it to the swap chain.
//
//   BARRIER D — texture: PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS
//     Back to the UAV state so next frame's Dispatch can write it again. Issued after the
//     present draw that read it, so GPU execution order is:
//         write (dispatch) -> read (present) -> write (next dispatch).
//   End of frame: texture = UNORDERED_ACCESS, back buffer = PRESENT — identical to start.
//
// Why one texture can be both UAV and SRV: the texture object is the same GPU memory, but an
// SRV and a UAV are two different views/descriptors over it, and D3D12 forbids using it as both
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

    // info.time drives the plasma animation (--freeze-time pins the phase for screenshots).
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

        // Both passes use descriptors from the SAME shader-visible heap; a reset command list
        // clears the heap binding, so set it once here before either root descriptor table.
        ID3D12DescriptorHeap* heaps[] = {m_resources.DescriptorHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);

        // ===================================================================
        // PASS 1: compute_plasma.hlsl fills the RGBA8_UNORM UAV texture
        // ===================================================================
        ComputeShaderResources::ComputeParams params{};
        params.time = time;
        params.width = static_cast<float>(m_context->Width());
        params.height = static_cast<float>(m_context->Height());
        params.padding = 0.0f;

        cmdList->SetComputeRootSignature(m_resources.ComputeRootSignature());
        cmdList->SetPipelineState(m_resources.ComputePipelineState());
        // b0: 4 DWORDs = 16 bytes (time, width, height, padding).
        cmdList->SetComputeRoot32BitConstants(0, 4, &params, 0);
        // Root parameter 1: UAV descriptor table (u0).
        cmdList->SetComputeRootDescriptorTable(1, m_resources.UavTableHandle());
        // 8x8 threads/group -> 160 x 90 groups covers 1280x720 exactly.
        cmdList->Dispatch(m_resources.DispatchGroupsX(), m_resources.DispatchGroupsY(), 1);

        // UAV write -> SRV read: transition the texture from UNORDERED_ACCESS to
        // PIXEL_SHADER_RESOURCE. This both changes the layout/usage state and orders the compute
        // writes before the present pass samples the texture.
        D3D12_RESOURCE_BARRIER textureBarrier{};
        textureBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        textureBarrier.Transition.pResource = m_resources.Texture();
        textureBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        textureBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        textureBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmdList->ResourceBarrier(1, &textureBarrier);

        // ===================================================================
        // PASS 2: present the same texture to the back buffer
        // (unmodified render_to_texture_present.hlsl: SV_VertexID fullscreen triangle + POINT/CLAMP)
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
        // Root parameter 0: SRV descriptor table (t0) pointing at the texture just filled.
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.SrvTableHandle());

        // No vertex/index buffer: VSMain builds the fullscreen triangle from SV_VertexID 0..2.
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // Back buffer back to PRESENT for the swap-chain Present in EndFrame.
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // Texture back to UNORDERED_ACCESS so the next frame's dispatch can write it again.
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