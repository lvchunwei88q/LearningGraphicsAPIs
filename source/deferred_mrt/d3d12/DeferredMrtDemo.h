// ---------------------------------------------------------------------------
// [Deferred MRT] D3D12 example — per-frame recording (two passes)
//
// DeferredMrtResources.h creates everything once (two root signatures, two PSOs, the two G-buffer
// color targets + depth + RTV/DSV/SRV heaps, cube buffers); this file records the two passes:
//
//   PASS 1 — G-buffer (cube -> 2 color targets + depth)
//     OMSetRenderTargets(2, {albedo RTV, normal RTV}, FALSE, &depth DSV), clear both color targets
//     and depth to 1.0, bind the G-buffer root signature / PSO, upload {mvp, world} as 32 DWORDs
//     of b0 root constants, draw the 36-index cube. The pixel shader writes SV_Target0 (albedo)
//     and SV_Target1 (world normal encoded *0.5+0.5).
//     Run one ResourceBarrier batch with three transitions:
//       albedo : RENDER_TARGET       -> PIXEL_SHADER_RESOURCE
//       normal : RENDER_TARGET       -> PIXEL_SHADER_RESOURCE
//       depth  : DEPTH_WRITE         -> PIXEL_SHADER_RESOURCE
//
//   PASS 2 — lighting (fullscreen triangle reads G-buffer + depth -> back buffer)
//     Barrier: back buffer PRESENT -> RENDER_TARGET.
//     OMSetRenderTargets(1, &backBufferRTV, FALSE, nullptr) (pDSV = nullptr), clear it, bind the
//     lighting root signature / PSO, set the SRV heap and descriptor table t0..t2, draw the
//     fullscreen triangle (DrawInstanced(3, 1, 0, 0), no vertex buffer). The left half shows
//     N.L lighting from albedo+normal; the right half visualizes linearized depth sampled as an
//     SRV, proving the depth transition works.
//     Barrier: back buffer RENDER_TARGET -> PRESENT.
//     Reverse the three G-buffer transitions (PIXEL_SHADER_RESOURCE -> RENDER_TARGET / DEPTH_WRITE)
//     so the next frame's pass 1 can write them again.
//
// Why each barrier exists:
//   D3D12 resource states are tracked per resource; a resource cannot be both an RTV write target
//   (or DSV write target) and an SRV read source at the same time. The G-buffer color targets are
//   cleared/written as RENDER_TARGET in pass 1 and sampled as SRVs in pass 2; the depth texture is
//   written through its DSV (DEPTH_WRITE) in pass 1 and sampled through R32_FLOAT SRV in pass 2.
//   The reverse transitions at the end of the frame leave every target in its initial state for
//   the next frame. The debug layer reports any missing transition.
//
// Draw calls per frame: 2 (one DrawIndexedInstanced for the cube in the G-buffer pass, one
// DrawInstanced(3,1) for the lighting fullscreen triangle).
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

    // info.time drives the cube rotation exactly like depth_test (--freeze-time pins it).
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitForGpu(); only demo-owned resources are released here.
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    // Must match FrameData in shaders/deferred_mrt_gbuffer.hlsl: two row-major float4x4 matrices,
    // uploaded to HLSL's default column-major cbuffer exactly like the other demos.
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
        // PASS 1: G-buffer — cube -> albedo SV_Target0 + normal SV_Target1 + depth
        // ===================================================================
        const D3D12_CPU_DESCRIPTOR_HANDLE gbufferRtvs[DeferredMrtResources::kGbufferTargetCount] = {
            m_resources.AlbedoRtvHandle(),
            m_resources.NormalRtvHandle(),
        };
        const D3D12_CPU_DESCRIPTOR_HANDLE gbufferDsv = m_resources.DepthDsvHandle();
        cmdList->OMSetRenderTargets(DeferredMrtResources::kGbufferTargetCount, gbufferRtvs,
                                    FALSE, &gbufferDsv);

        // Clear values must match the clear values the resources were created with (the albedo
        // background and +Z normal keep the fullscreen lighting pass well-defined everywhere).
        const float albedoClear[4] = {0.08f, 0.10f, 0.14f, 1.0f};
        const float normalClear[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        cmdList->ClearRenderTargetView(gbufferRtvs[0], albedoClear, 0, nullptr);
        cmdList->ClearRenderTargetView(gbufferRtvs[1], normalClear, 0, nullptr);
        cmdList->ClearDepthStencilView(gbufferDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        cmdList->SetGraphicsRootSignature(m_resources.GbufferRootSignature());
        cmdList->SetPipelineState(m_resources.GbufferPipelineState());

        // Same camera / animation / MVP assembly as depth_test, so a frozen screenshot of the
        // lighting half shows the same cube pose as d3d12_depth_test.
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

        // Scene root constants b0: 32 DWORDs = 128 bytes = {mvp, world}.
        cmdList->SetGraphicsRoot32BitConstants(0, 32, &frame, 0);

        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(DeferredMrtResources::kCubeIndexCount, 1, 0, 0, 0);

        // Transition all three G-buffer resources from write targets to SRV sources in one batch.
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
        // PASS 2: lighting — G-buffer SRVs + depth -> back buffer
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

        // The SRV heap must be set on the command list BEFORE binding the descriptor table.
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.GbufferSrvTableHandle());

        // No vertex/index buffer: VSMain builds the fullscreen triangle from SV_VertexID 0..2.
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // Back buffer goes back to PRESENT for the swap-chain Present in EndFrame.
        const D3D12_RESOURCE_BARRIER toPresent = TransitionBarrier(
            backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        cmdList->ResourceBarrier(1, &toPresent);

        // Reverse the three G-buffer transitions so the next frame's pass 1 can write them again.
        // Issued after the lighting draw that sampled them, so execution order is:
        // write (pass 1) -> read (pass 2) -> write (next frame).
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

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    DeferredMrtResources m_resources;
};

} // namespace demo