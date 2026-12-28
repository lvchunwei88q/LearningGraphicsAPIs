// ---------------------------------------------------------------------------
// [Compute Buffer Readback] D3D12 example — per-frame recording
//
// The interesting part happens ONCE, on the first DrawFrame:
//   ComputeBufferReadbackResources::RunValidation() records and submits the compute Dispatch,
//   UAV barrier, CopyBufferRegion into the READBACK heap, waits on a fence, and compares the
//   1024 float4 results with the CPU reference (tolerance 0). Its result decides ExitOk().
//
// Every frame after that only draws the already-validated output buffer as 32x32 colour blocks
// with a fullscreen triangle (compute_readback_present.hlsl). The output buffer was transitioned
// to PIXEL_SHADER_RESOURCE at the end of the one-shot validation command list, so the present
// pass only binds it as an SRV; there is no per-frame compute, no per-frame transition and no
// per-frame readback. The image is intentionally static (--freeze-time has no visual effect), so
// the screenshot is reproducible and the validation result is independent of frame timing.
//
// --expect-failure (negative control):
//   ConfigureExpectFailure(true) makes the first DrawFrame tell the shader to drop the final +1
//   on the last element's X channel. The readback comparison must report exactly that mismatch
//   (element 1023, channel 0, delta -1.0) and return a non-zero exit code; IsFinished() ends the
//   run after the first frame so the negative control exits promptly without needing --frames.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include "AppCommon.h"
#include "Check.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ComputeBufferReadbackResources.h"

namespace demo {

class ComputeBufferReadbackDemo {
public:
    // Called by DemoRunner after Init and before the first DrawFrame when --expect-failure was
    // parsed. Nothing GPU-side has run yet, so storing the flag is enough.
    void ConfigureExpectFailure(bool expectFailure) {
        m_expectFailure = expectFailure;
        if (m_expectFailure) {
            LOG_INFO("[ComputeReadback] --expect-failure: negative control enabled; the shader will drop +1 on the last element's X channel and the run must exit non-zero");
        }
    }

    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    void DrawFrame(d3d12::Context&, const common::FrameInfo&) {
        // One-shot GPU compute + readback + numeric validation happens on the first frame, after
        // DemoRunner has delivered --expect-failure (ConfigureExpectFailure) and before the
        // output buffer is presented. This is the only place where the compute shader runs.
        if (!m_resources.ValidationRan()) {
            m_resources.RunValidation(m_expectFailure);
        }
        RenderPresentFrame();
    }

    // Called by DemoRunner after WaitForGpu(); only the demo-owned resources are released here.
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

    // --expect-failure is a negative control: the readback check is supposed to fail, so stop
    // after the first presented frame instead of waiting for --frames or the window to close.
    // A normal run stays open until --frames is reached or the user closes the window.
    bool IsFinished() const { return m_expectFailure && m_resources.ValidationRan(); }

    // True only when the normal readback validation matched all 1024 elements. For
    // --expect-failure this is always false so DemoRunner returns exit code 1 (the deliberate
    // mismatch must not be mistaken for success).
    bool ExitOk() const { return m_resources.ExitOk(); }

private:
    void RenderPresentFrame() {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        // A reset command list forgets its descriptor heap; set the one CBV_SRV_UAV heap that holds
        // the output SRV at entry [2] before binding root parameter 0.
        ID3D12DescriptorHeap* heaps[] = {m_resources.DescriptorHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);

        // --- back buffer: PRESENT -> RENDER_TARGET (the swap chain hands buffers back in PRESENT) ---
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER toRenderTarget{};
        toRenderTarget.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRenderTarget.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        toRenderTarget.Transition.pResource = backBuffer;
        toRenderTarget.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        // --- bind the single RTV, clear, and set viewport/scissor from the current back-buffer size ---
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);

        D3D12_VIEWPORT viewport{};
        viewport.TopLeftX = 0.0f;
        viewport.TopLeftY = 0.0f;
        viewport.Width = static_cast<float>(m_context->Width());
        viewport.Height = static_cast<float>(m_context->Height());
        viewport.MinDepth = 0.0f;
        viewport.MaxDepth = 1.0f;
        cmdList->RSSetViewports(1, &viewport);

        D3D12_RECT scissor{};
        scissor.left = 0;
        scissor.top = 0;
        scissor.right = static_cast<LONG>(m_context->Width());
        scissor.bottom = static_cast<LONG>(m_context->Height());
        cmdList->RSSetScissorRects(1, &scissor);

        // --- present pass: fullscreen triangle reading the compute output buffer as StructuredBuffer t0 ---
        // The buffer was left in PIXEL_SHADER_RESOURCE by the one-shot validation command list (which
        // copied it out while it was in COPY_SOURCE, then transitioned it here). It is only read
        // from now on, so no per-frame transition or UAV barrier is needed on the output buffer.
        cmdList->SetGraphicsRootSignature(m_resources.PresentRootSignature());
        cmdList->SetPipelineState(m_resources.PresentPipelineState());
        // Root parameter 0: SRV table (t0) -> descriptor heap entry [2] (output buffer, read-only).
        cmdList->SetGraphicsRootDescriptorTable(0, m_resources.OutputSrvTableHandle());
        // No vertex/index buffer and no input layout: VSMain generates positions from SV_VertexID.
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // --- back buffer: RENDER_TARGET -> PRESENT so EndFrame -> Present can hand it back ---
        D3D12_RESOURCE_BARRIER toPresent{};
        toPresent.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toPresent.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        toPresent.Transition.pResource = backBuffer;
        toPresent.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toPresent.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toPresent.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toPresent);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr;
    ComputeBufferReadbackResources m_resources;
    bool m_expectFailure = false;
};

} // namespace demo