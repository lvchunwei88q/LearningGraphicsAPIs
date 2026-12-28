// ---------------------------------------------------------------------------
// [Compute Buffer Readback] Vulkan example — per-frame recording
//
// The interesting part happens ONCE, on the first DrawFrame:
//   ComputeBufferReadbackResources::RunValidation() records and submits the compute dispatch,
//   buffer barrier, vkCmdCopyBuffer into the host-visible staging buffer, waits on a VkFence,
//   maps it and compares 1024 float4 results with the CPU reference (tolerance 0). Its result
//   decides ExitOk().
//
// Every frame after that only draws the already-validated output buffer as 32x32 colour blocks
// with a fullscreen triangle (compute_readback_present.hlsl) through VkContext's own render pass.
// The output buffer is never written again after the one-shot validation, so the present pass
// only binds it as a read-only storage buffer in the fragment stage; there is no per-frame
// compute, no per-frame barrier and no per-frame readback. The image is intentionally static
// (--freeze-time has no visual effect), so the screenshot is reproducible and the validation
// result is independent of frame timing.
//
// --expect-failure (negative control):
//   ConfigureExpectFailure(true) makes the first DrawFrame push breakLastElement = 1, telling the
//   shader to drop the final +1 on the last element's X channel. The readback comparison must
//   report exactly that mismatch (element 1023, channel 0, delta -1.0) and return a non-zero exit
//   code; IsFinished() ends the run after the first frame so the negative control exits promptly
//   without needing --frames.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "Log.h"
#include "VkCheck.h"
#include "ComputeReadbackResources.h"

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

    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    void DrawFrame(vk::Context&, const common::FrameInfo&) {
        // One-shot GPU compute + readback + numeric validation happens on the first frame, after
        // DemoRunner has delivered --expect-failure (ConfigureExpectFailure) and before the
        // output buffer is presented. This is the only place where the compute shader runs.
        if (!m_resources.ValidationRan()) {
            m_resources.RunValidation(m_expectFailure);
        }
        RenderPresentFrame();
    }

    // Called by DemoRunner after WaitIdle(); only the demo-owned resources are released here.
    void Shutdown(vk::Context&) {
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
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        const VkExtent2D extent = m_context->Extent();
        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // VkContext's own render pass: color attachment = swap chain format, loadOp CLEAR =
        // kClearColor, initialLayout UNDEFINED, finalLayout PRESENT_SRC_KHR, so the back buffer
        // needs no manual barrier (D3D12 transitions PRESENT -> RENDER_TARGET -> PRESENT by hand).
        VkClearValue backBufferClear{};
        backBufferClear.color.float32[0] = common::kClearColor[0];
        backBufferClear.color.float32[1] = common::kClearColor[1];
        backBufferClear.color.float32[2] = common::kClearColor[2];
        backBufferClear.color.float32[3] = common::kClearColor[3];

        VkRenderPassBeginInfo presentPass{};
        presentPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        presentPass.renderPass = m_context->RenderPass();
        presentPass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        presentPass.renderArea.offset = {0, 0};
        presentPass.renderArea.extent = extent;
        presentPass.clearValueCount = 1;
        presentPass.pClearValues = &backBufferClear;

        vkCmdBeginRenderPass(cmd, &presentPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipeline());

        // Present set 0 binding 0: the validated output buffer as a read-only storage buffer
        // (D3D12: root descriptor table with the output SRV at heap entry [2]).
        const VkDescriptorSet presentSet = m_resources.PresentDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipelineLayout(),
                                0, 1, &presentSet, 0, nullptr);

        // No vertex or index buffer: VSMain builds the fullscreen triangle from gl_VertexIndex 0..2
        // (D3D12: IASetPrimitiveTopology(TRIANGLELIST) + DrawInstanced(3, 1, 0, 0)).
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)
    ComputeBufferReadbackResources m_resources;
    bool m_expectFailure = false;
};

} // namespace demo