// ---------------------------------------------------------------------------
// [Instancing] D3D12 example — per-frame recording
//
// InstancingResources.h creates everything once (root signature, PSO, depth target, 8-vertex cube,
// 36-index buffer and the 125-entry instance buffer generated with a fixed-seed xorshift32); this
// file only does the tiny per-frame work:
//   * build ONE 128-byte SceneConstants block: fixed viewProj + fieldRotation = RotateY(time * 0.25).
//     The 125 instance matrices are never recomputed or re-uploaded after Init.
//   * reset/bind/record exactly ONE indexed instanced draw:
//       DrawIndexedInstanced(36, 125, 0, 0, 0)  -> draw calls per frame: 1
//     The input assembler runs the vertex shader for 36 indices x 125 instances while stepping
//     through the instance buffer once per instance (InstanceDataStepRate = 1).
//
// Per-frame binding order (D3D12 <-> Vulkan):
//   SetGraphicsRootSignature                              <-> vkCmdBindPipeline
//   SetRoot32BitConstants(0, 32, scene) / 128 bytes       <-> vkCmdPushConstants(128 bytes, VERTEX, offset 0)
//   IASetVertexBuffers(0, 2, {cubeView, instanceView})    <-> vkCmdBindVertexBuffers(0, 2, {vb, instances}, {0, 0})
//   IASetIndexBuffer                                      <-> vkCmdBindIndexBuffer
//   DrawIndexedInstanced(36, 125, 0, 0, 0)                <-> vkCmdDrawIndexed(36, 125, 0, 0, 0)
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
#include "InstancingResources.h"
#include "Log.h"

namespace demo {

class InstancingDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        // viewProj is fixed for the whole run; only fieldRotation changes per frame.
        m_scene = InstancingResources::MakeBaseSceneConstants(context.Width(), context.Height());
    }

    // info.time drives the whole-field spin (--freeze-time pins it for reproducible screenshots).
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
        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.PipelineState());

        // Per-frame CPU work for the scene: ONE RotateY matrix in the 128-byte constants block.
        // The 125 instance matrices were generated once at startup and stay untouched in the
        // upload-heap instance buffer (zero per-instance CPU cost per frame).
        InstancingResources::SceneConstants scene = m_scene;
        scene.fieldRotation = common::RotateY(time * InstancingResources::kFieldSpinSpeed);
        cmdList->SetGraphicsRoot32BitConstants(0, 32, &scene, 0);

        // Two vertex buffers: slot 0 = 8 cube corners (per vertex), slot 1 = 125 instances
        // (per instance, step rate 1 as declared in the input layout).
        const D3D12_VERTEX_BUFFER_VIEW vertexBuffers[2] = {
            m_resources.VertexBufferView(),
            m_resources.InstanceBufferView(),
        };
        cmdList->IASetVertexBuffers(0, 2, vertexBuffers);
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // THE whole point of the example: one draw call for all 125 cubes.
        // DrawIndexedInstanced(IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation)
        cmdList->DrawIndexedInstanced(InstancingResources::kCubeIndexCount,
                                      InstancingResources::kInstanceCount, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    InstancingResources m_resources;
    InstancingResources::SceneConstants m_scene{};
};

} // namespace demo