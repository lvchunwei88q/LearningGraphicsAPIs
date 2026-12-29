// ---------------------------------------------------------------------------
// [Resource States] D3D12 example — per-frame recording of the full state cycle
//
// One offscreen R8G8B8A8_UNORM texture ("offscreen") walks this exact sequence every frame,
// and every transition is an explicit ResourceBarrier logged as
//   [STATE] offscreen: <from> -> <to>
// (five lines per frame, in this exact order):
//
//   1. RENDER_TARGET -> PIXEL_SHADER_RESOURCE
//        pass 1 rendered the depth_test rotating cube into offscreen (with a D32_FLOAT DSV).
//        Pass 2 ("display 1") binds offscreen as t0 SRV and writes inverted colors to back buffer.
//   2. PIXEL_SHADER_RESOURCE -> COPY_SOURCE
//        blit offscreen -> copyTarget with CopyTextureRegion. copyTarget stays COPY_DEST forever
//        (it is never sampled or rendered to), so it needs no barrier.
//   3. COPY_SOURCE -> UNORDERED_ACCESS
//        compute shader in-place tints offscreen through u0: rgb = rgb * 0.8 + (0.10, 0.04, 0).
//        A D3D12 UAV barrier follows Dispatch before the state transition (not a [STATE] line).
//   4. UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE
//        final display samples offscreen again (same display PSO) and overwrites the back buffer;
//        the captured frozen frame therefore shows the compute-tinted result.
//   5. PIXEL_SHADER_RESOURCE -> RENDER_TARGET
//        returns offscreen to its initial state for the next frame's pass 1.
//
// Back buffer transitions PRESENT -> RENDER_TARGET at frame start and RENDER_TARGET -> PRESENT at
// frame end (standard, not counted in the [STATE] offscreen lines). Depth buffer stays DEPTH_WRITE
// and copyTarget stays COPY_DEST for the whole run.
//
// Why each barrier exists:
//   D3D12 tracks resource states per resource; a resource cannot be written as an RTV/DSV/UAV or
//   read by a CopyTextureRegion while in a state that does not allow that access. The debug layer
//   reports any missing transition. The reverse transition at the end closes the cycle.
//
// Draw/dispatch calls per frame: 3 draws (scene cube, display 1, final display) + 1 compute
// Dispatch(ceil(width/8), ceil(height/8), 1) + 1 CopyTextureRegion.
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
    struct SceneTransform {
        common::float4x4 mvp;
    };
    static_assert(sizeof(SceneTransform) == 64, "SceneTransform must be 64 bytes (one float4x4)");

    struct ComputeParams {
        std::uint32_t width;
        std::uint32_t height;
    };
    static_assert(sizeof(ComputeParams) == 8, "ComputeParams must be 8 bytes (width, height)");

    // D3D12_RESOURCE_STATES names used in the [STATE] log lines. Only the states this demo
    // actually uses are listed; anything else prints UNKNOWN.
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

    // Issue one transition barrier and log it in the fixed format:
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
        // No vertex/index buffer: VSMain builds the fullscreen triangle from SV_VertexID 0..2.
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

        // Back buffer: PRESENT -> RENDER_TARGET once for the whole frame (both display passes
        // draw to it; compute/copy use separate resources, so it can stay RENDER_TARGET).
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
        // PASS 1: scene -> offscreen texture (RENDER_TARGET) + depth (DEPTH_WRITE)
        // ===================================================================
        const D3D12_CPU_DESCRIPTOR_HANDLE offscreenRtv = m_resources.OffscreenRtvHandle();
        const D3D12_CPU_DESCRIPTOR_HANDLE depthDsv = m_resources.DepthDsvHandle();
        cmdList->OMSetRenderTargets(1, &offscreenRtv, FALSE, &depthDsv);
        cmdList->ClearRenderTargetView(offscreenRtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(depthDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        cmdList->SetGraphicsRootSignature(m_resources.SceneRootSignature());
        cmdList->SetPipelineState(m_resources.ScenePipelineState());

        // Same camera / animation / MVP assembly as depth_test, so a frozen screenshot matches
        // d3d12_depth_test's cube pose (before the display inversion/tint).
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

        // Scene root constants b0: 16 DWORDs = 64 bytes = {mvp}.
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &transform, 0);

        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(ResourceStatesResources::kCubeIndexCount, 1, 0, 0, 0);

        // ===================================================================
        // TRANSITION 1: RENDER_TARGET -> PIXEL_SHADER_RESOURCE, display pass 1
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmdList->ClearRenderTargetView(backBufferRtv, common::kClearColor, 0, nullptr);
        DrawDisplay(cmdList, m_resources, backBufferRtv, srvUavHeap);

        // ===================================================================
        // TRANSITION 2: PIXEL_SHADER_RESOURCE -> COPY_SOURCE, copy to second texture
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
        // copyTarget was created in COPY_DEST and is never used for anything else, so it is
        // always in the required destination state (no per-frame transition).
        cmdList->CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, nullptr);

        // ===================================================================
        // TRANSITION 3: COPY_SOURCE -> UNORDERED_ACCESS, compute tints offscreen in place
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

        // UAV barrier: make the compute shader's u0 writes visible to the next fragment-shader
        // reads. Not a state transition, so it is not a [STATE] line; the debug layer would flag
        // a missing UAV barrier between a UAV write and the following SRV read.
        {
            D3D12_RESOURCE_BARRIER uavBarrier{};
            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarrier.UAV.pResource = offscreen;
            cmdList->ResourceBarrier(1, &uavBarrier);
        }

        // ===================================================================
        // TRANSITION 4: UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE, final display
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        // Second display pass overwrites the back buffer; the captured frame shows the tinted
        // result, proving the UAV write actually happened and transition 4 made it sampleable.
        DrawDisplay(cmdList, m_resources, backBufferRtv, srvUavHeap);

        // ===================================================================
        // TRANSITION 5: PIXEL_SHADER_RESOURCE -> RENDER_TARGET, closing the cycle
        // ===================================================================
        Transition(cmdList, offscreen, "offscreen",
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);

        // Back buffer: RENDER_TARGET -> PRESENT for the swap-chain Present in EndFrame.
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

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    ResourceStatesResources m_resources;
};

} // namespace demo