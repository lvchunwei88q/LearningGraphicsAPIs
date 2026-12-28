// ---------------------------------------------------------------------------
// [Texture Sampling] D3D12 example — per-frame recording
//
// TextureSamplingResources.h creates everything once (root signature, PSO, depth target, vertex/
// index buffers, the 64x64 procedural texture, staging upload and SRV); this file only does the
// work that repeats every frame: compute the MVP, bind the root constants + SRV descriptor table,
// bind the cube buffers and issue the indexed draw.
//
// Per-frame binding order (D3D12 <-> Vulkan):
//   SetGraphicsRootSignature                      <-> vkCmdBindPipeline + layout (once per command buffer)
//   SetPipelineState                              <-> vkCmdBindPipeline
//   SetGraphicsRoot32BitConstants(0, 16, mvp)     <-> vkCmdPushConstants(64 bytes, VERTEX, offset 0)
//   SetDescriptorHeaps + SetGraphicsRootDescriptorTable(1, srv) <-> vkCmdBindDescriptorSets(set 0)
//   IASetVertexBuffers / IASetIndexBuffer         <-> vkCmdBindVertexBuffers / vkCmdBindIndexBuffer
//   DrawIndexedInstanced(36, 1, 0, 0, 0)          <-> vkCmdDrawIndexed(36, 1, 0, 0, 0)
// The sampler s0 is static in the D3D12 root signature, so it has no bind call here; Vulkan writes
// its VkSampler into descriptor set 0 binding 1 when the descriptor set is updated.
//
// Animation and camera match depth_test (world = RotateY(time * 0.8) * RotateX(time * 0.48),
// LookAt({2.6, 2.0, 3.4}) and Perspective(0.9 rad, aspect, 0.1, 100)), so with --freeze-time the
// two examples show the same cube at the same orientation — the only difference is color vs texture.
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

    // info.time drives the cube rotation (frozen to a fixed value by --freeze-time for screenshots).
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

        // A reset command list forgets its root signature and PSO; bind both every frame.
        // The static sampler s0 lives inside the root signature, so no sampler binding is needed.
        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.PipelineState());

        // Same MVP assembly as depth_test: column-vector order P * (V * W), uploaded as 64 raw bytes.
        // HLSL reads them transposed via its default column-major layout and uses mul(pos, mvp).
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));

        // Root constants b0 (root parameter 0), 16 DWORDs = 64 bytes; updated every frame.
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        // SRV descriptor table (root parameter 1): the heap must be set on the command list BEFORE
        // the table is bound, otherwise the debug layer reports an invalid descriptor handle.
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