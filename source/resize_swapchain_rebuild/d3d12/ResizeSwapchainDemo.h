// ---------------------------------------------------------------------------
// [Resize + Swap Chain Rebuild] D3D12 example — frame recording, Resize path, --resize-test
//
// Scene: the depth_test rotating cube (shared shaders/depth_test.hlsl reused unchanged, no copy).
// The point of this example is what happens when the window client area changes size.
//
// ===========================================================================
// 1. The Resize(width, height) path (one code path for manual drag and --resize-test)
// ===========================================================================
//   Manual window drag:
//     Window installs a Win32 subclass on the resizable GLFW window. While the user drags the
//     border, Windows sends WM_SIZE continuously; the subclass only records the pending size
//     (m_pendingWidth/Height). WM_EXITSIZEMOVE (mouse released) commits that size once into a
//     resize request; a non-drag WM_SIZE (maximize/restore) commits immediately. WM_SIZE with
//     SIZE_MINIMIZED (0x0) is ignored. DemoRunner then calls
//         demo.Resize(context, width, height)
//     with the committed size. Dragging therefore never rebuilds the swap chain every frame;
//     during the drag Windows simply stretches the last presented image, and a single rebuild
//     happens when the drag ends — what production engines do.
//   Automated script (--resize-test):
//     ConfigureResizeTest() turns on a scripted sequence (sizes below, 10 frames each) that calls
//     the same Resize(context, width, height) method directly — it does NOT bypass it.
//
//   What Resize does, in order:
//     1. width <= 0 || height <= 0 (minimized): log, remember pending size, return — NOTHING is
//        released or rebuilt; the last valid swap chain and depth buffer stay alive.
//     2. context.Resize(width, height):
//          a. WaitForGpu() — the GPU must be idle before any old back buffer is released;
//             in-flight command lists still reference them, ResizeBuffers would fail with
//             DXGI_ERROR_INVALID_CALL, and releasing under the GPU is a use-after-free;
//          b. release capture resources, RTV heap and old back buffer references;
//          c. ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0) — 0 = keep buffer count,
//             UNKNOWN = keep format, flags 0 = keep creation flags (must match the swap chain's
//             creation flags, which are none);
//          d. GetBuffer() the new back buffers, recreate the RTV heap/descriptors, update
//             context.Width()/Height(); HRESULT failure is logged and thrown (non-zero exit),
//             never ignored.
//     3. resources.RebuildDepthTarget(device, width, height) — the D32_FLOAT depth buffer and
//        its DSV are size-dependent, so they are released and recreated at the new size. Safe
//        to release here because context.Resize() already waited for the GPU.
//     4. Next frames compute viewport and scissor from context.Width()/Height(), and the
//        projection matrix's aspect from the same values — so no stale 1280x720 viewport can
//        survive a resize.
//
//   Why resizing only the viewport is wrong:
//     The back buffers still have the old pixel dimensions. Present scales the old image to the
//     new window (blurry/stretched), the depth buffer's dimensions still match the old size
//     (depth bounds mismatch against the new render target), and the debug layer reports that
//     the viewport/scissor or depth buffer do not match the render target. The swap-chain back
//     buffers themselves must be recreated by ResizeBuffers; the viewport is only one of the
//     pieces that follow the new size.
//
//   What is NOT rebuilt:
//     * The PSO (formats/shaders/states do not depend on pixel dimensions; viewport and scissor
//       are dynamic state, mvp is a per-frame constant).
//     * The vertex/index buffers and the root signature (size-independent).
//     * The depth STAYS in DEPTH_WRITE for its whole life; the new depth buffer starts in
//       DEPTH_WRITE and is cleared to 1.0 every frame.
//
// ===========================================================================
// 2. --resize-test (automated verification, no human dragging)
// ===========================================================================
//   Script: initial 1280x720 -> 10 frames -> resize(960,540) -> 10 frames ->
//           resize(1600,900) -> 10 frames -> resize(1280,720) -> 10 frames -> exit 0.
//   On the 10th frame of each size the demo requests a one-shot back-buffer capture (the same
//   path --screenshot uses, inside Context::EndFrame, BEFORE Present), checks that the captured
//   image really has the new dimensions and is not blank (self-test pixel count) and writes a
//   PPM resize_<W>x<H>.ppm (to --resize-out-dir, or the --screenshot directory, or cwd). The
//   log prints the actual back-buffer size and the viewport for each of the 4 sizes. Any failed
//   stage turns ExitOk() false -> DemoRunner exits with code 1.
//
//   Note: --resize-test calls Resize(context, ...) directly instead of going through the Win32
//   message loop, but it enters the identical Resize method that WM_SIZE/WM_EXITSIZEMOVE
//   triggers; both paths are therefore exercised by the same rebuild code.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "AppCommon.h"
#include "Check.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ResizeSwapchainResources.h"

namespace demo {

class ResizeSwapchainDemo {
public:
    // Tells DemoRunner to create a resizable GLFW window (only this demo opts in).
    static constexpr bool kResizableWindow = true;

    static constexpr int kResizeTestStageCount = 4;
    static constexpr int kResizeTestFramesPerStage = 10;
    // Scripted sizes: initial 1280x720, 960x540, 1600x900, back to 1280x720.
    static constexpr int kResizeTestSizes[kResizeTestStageCount][2] = {
        {1280, 720}, {960, 540}, {1600, 900}, {1280, 720},
    };

    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        LOG_INFO("[resize] initial back buffers %ux%u, viewport %ux%u", context.Width(),
                 context.Height(), context.Width(), context.Height());
    }

    // Optional DemoRunner hook: receives the parsed command line options.
    void ConfigureResizeTest(bool enabled, const std::string& outDir,
                             const std::string& screenshotPath) {
        m_resizeTestEnabled = enabled;
        m_resizeOutDir = outDir;
        m_screenshotPath = screenshotPath;
        if (m_resizeTestEnabled) {
            m_stage = 0;
            m_frameInStage = 0;
            m_resizeTestDone = false;
            m_resizeTestFailed = false;
            LOG_INFO("[resize-test] script: %dx%d x%d frames -> resize %dx%d -> x%d -> resize %dx%d -> x%d -> resize %dx%d -> x%d -> exit",
                     kResizeTestSizes[0][0], kResizeTestSizes[0][1], kResizeTestFramesPerStage,
                     kResizeTestSizes[1][0], kResizeTestSizes[1][1], kResizeTestFramesPerStage,
                     kResizeTestSizes[2][0], kResizeTestSizes[2][1], kResizeTestFramesPerStage,
                     kResizeTestSizes[3][0], kResizeTestSizes[3][1], kResizeTestFramesPerStage);
        }
    }

    // The one Resize entry point: DemoRunner calls it for committed WM_SIZE/WM_EXITSIZEMOVE
    // requests, and the --resize-test script calls it for its internal size switches.
    void Resize(d3d12::Context& context, int width, int height) {
        if (width <= 0 || height <= 0) {
            // Minimized / zero client area: never touch the swap chain, back buffers or depth
            // target. Remember the pending size and wait for the next valid resize.
            m_pendingWidth = width;
            m_pendingHeight = height;
            LOG_INFO("[resize] request %dx%d (minimized/zero size): deferred, keeping swap chain %ux%u and depth %ux%u",
                     width, height, context.Width(), context.Height(), context.Width(),
                     context.Height());
            return;
        }
        m_pendingWidth = 0;
        m_pendingHeight = 0;

        // 1) Context: WaitForGpu + release RTV/back buffers + ResizeBuffers + new back buffers/RTVs.
        const bool rebuilt = context.Resize(static_cast<UINT>(width), static_cast<UINT>(height));
        if (!rebuilt) {
            return; // same size (or context refused): nothing depends on a rebuild
        }

        // 2) Demo-owned size-dependent resources: depth buffer + DSV. Safe now: WaitForGpu()
        //    inside context.Resize() guaranteed no in-flight GPU work touches the old depth.
        m_resources.RebuildDepthTarget(context.Device(), context.Width(), context.Height());

        if (context.Width() != static_cast<UINT>(width) ||
            context.Height() != static_cast<UINT>(height)) {
            LOG_ERROR("[resize] size mismatch after rebuild: requested %dx%d, context reports %ux%u",
                      width, height, context.Width(), context.Height());
            m_resizeTestFailed = true;
            return;
        }
        LOG_INFO("[resize] viewport/scissor updated to %ux%u, depth target %ux%u recreated; PSO, root signature and vertex/index buffers kept (size-independent)",
                 context.Width(), context.Height(), context.Width(), context.Height());
    }

    void DrawFrame(d3d12::Context& context, const common::FrameInfo& info) {
        if (m_resizeTestEnabled && !m_resizeTestDone) {
            StepResizeTest(context, info);
            return;
        }
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitForGpu() on exit.
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

    // Optional DemoRunner hooks used by --resize-test.
    bool IsFinished() const { return m_resizeTestEnabled && m_resizeTestDone; }
    bool ExitOk() const { return !m_resizeTestFailed; }

private:
    // =======================================================================
    // --resize-test state machine: 10 frames per size, capture + verify + PPM on the 10th frame,
    // then call Resize() to move to the next scripted size.
    // =======================================================================
    void StepResizeTest(d3d12::Context& context, const common::FrameInfo& info) {
        ++m_frameInStage;
        const bool lastFrameOfStage = (m_frameInStage >= kResizeTestFramesPerStage);
        if (lastFrameOfStage) {
            // Arm a one-shot capture for THIS frame: EndFrame reads the back buffer after the
            // command list finishes and before Present, at the current (resized) dimensions.
            context.RequestCapture();
        }
        RenderFrame(info.time);
        if (!lastFrameOfStage) {
            return;
        }
        context.CancelCaptureRequest();

        VerifyStage(context);
        AdvanceStage(context);
    }

    static std::size_t CountNonBackgroundPixels(const std::vector<std::uint8_t>& rgba,
                                                std::uint32_t width, std::uint32_t height) {
        if (width == 0 || height == 0 ||
            rgba.size() != static_cast<std::size_t>(width) * height * 4) {
            return 0;
        }
        // Same criterion as common::DemoRunner's self-test: corner pixel is the clear color,
        // count pixels whose summed channel difference exceeds the UNORM rounding threshold.
        const int backgroundR = rgba[0];
        const int backgroundG = rgba[1];
        const int backgroundB = rgba[2];
        std::size_t differing = 0;
        const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
        for (std::size_t i = 0; i < pixelCount; ++i) {
            const int dr = std::abs(static_cast<int>(rgba[i * 4 + 0]) - backgroundR);
            const int dg = std::abs(static_cast<int>(rgba[i * 4 + 1]) - backgroundG);
            const int db = std::abs(static_cast<int>(rgba[i * 4 + 2]) - backgroundB);
            if (dr + dg + db > 24) {
                ++differing;
            }
        }
        return differing;
    }

    void VerifyStage(d3d12::Context& context) {
        const int expectedW = kResizeTestSizes[m_stage][0];
        const int expectedH = kResizeTestSizes[m_stage][1];

        std::vector<std::uint8_t> rgba;
        std::uint32_t capturedW = 0;
        std::uint32_t capturedH = 0;
        const bool captured = context.CaptureBackBuffer(rgba, capturedW, capturedH);
        const std::size_t differing =
            captured ? CountNonBackgroundPixels(rgba, capturedW, capturedH) : 0;

        const bool dimensionsMatch = captured && capturedW == static_cast<std::uint32_t>(expectedW) &&
                                     capturedH == static_cast<std::uint32_t>(expectedH) &&
                                     context.Width() == capturedW && context.Height() == capturedH;
        const bool pass = dimensionsMatch && differing > 0;

        if (!pass) {
            LOG_ERROR("[resize-test] stage %d/%d %dx%d: FAIL (captured=%d capturedSize=%ux%u backBuffer=%ux%u viewport=%ux%u differingPixels=%zu)",
                      m_stage + 1, kResizeTestStageCount, expectedW, expectedH, captured ? 1 : 0,
                      capturedW, capturedH, context.Width(), context.Height(), context.Width(),
                      context.Height(), differing);
            m_resizeTestFailed = true;
            return;
        }

        LOG_INFO("[resize-test] stage %d/%d %dx%d: back buffer actual %ux%u, viewport %ux%u, self-test PASS: %zu pixels differ from clear color",
                 m_stage + 1, kResizeTestStageCount, expectedW, expectedH, context.Width(),
                 context.Height(), context.Width(), context.Height(), differing);

        WriteStagePpm(rgba, capturedW, capturedH);
    }

    void WriteStagePpm(const std::vector<std::uint8_t>& rgba, std::uint32_t width,
                       std::uint32_t height) {
        std::filesystem::path directory = m_resizeOutDir.empty()
                                              ? std::filesystem::path(".")
                                              : std::filesystem::path(m_resizeOutDir);
        // If no explicit out dir was given but --screenshot points somewhere, place the per-size
        // PPMs next to that screenshot instead of the working directory.
        if (m_resizeOutDir.empty() && !m_screenshotPath.empty()) {
            const std::filesystem::path parent =
                std::filesystem::path(m_screenshotPath).parent_path();
            if (!parent.empty()) {
                directory = parent;
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        const std::filesystem::path path =
            directory / ("resize_" + std::to_string(width) + "x" + std::to_string(height) + ".ppm");

        std::ofstream out(path, std::ios::binary);
        if (!out) {
            LOG_ERROR("[resize-test] failed to open %s for writing", path.string().c_str());
            m_resizeTestFailed = true;
            return;
        }
        char header[64];
        const int headerLength = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n", width, height);
        out.write(header, headerLength);

        const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
        std::vector<std::uint8_t> rgb(pixelCount * 3);
        for (std::size_t i = 0; i < pixelCount; ++i) {
            rgb[i * 3 + 0] = rgba[i * 4 + 0];
            rgb[i * 3 + 1] = rgba[i * 4 + 1];
            rgb[i * 3 + 2] = rgba[i * 4 + 2];
        }
        out.write(reinterpret_cast<const char*>(rgb.data()),
                  static_cast<std::streamsize>(rgb.size()));
        if (!out.good()) {
            LOG_ERROR("[resize-test] write failed for %s", path.string().c_str());
            m_resizeTestFailed = true;
            return;
        }
        LOG_INFO("[resize-test] screenshot saved: %s (%ux%u, PPM P6 RGBA->RGB)",
                 path.string().c_str(), width, height);
    }

    void AdvanceStage(d3d12::Context& context) {
        const int nextStage = m_stage + 1;
        if (nextStage >= kResizeTestStageCount) {
            m_resizeTestDone = true;
            LOG_INFO("[resize-test] finished: %d sizes x %d frames verified, result=%s",
                     kResizeTestStageCount, kResizeTestFramesPerStage,
                     m_resizeTestFailed ? "FAIL" : "PASS");
            return;
        }
        m_stage = nextStage;
        m_frameInStage = 0;
        const int targetWidth = kResizeTestSizes[nextStage][0];
        const int targetHeight = kResizeTestSizes[nextStage][1];
        LOG_INFO("[resize-test] scripted resize (same Resize() path as WM_SIZE/WM_EXITSIZEMOVE): -> %dx%d",
                 targetWidth, targetHeight);
        Resize(context, targetWidth, targetHeight);
    }

    // =======================================================================
    // Normal per-frame recording: depth_test cube into the current back buffer.
    // Viewport, scissor and projection aspect are derived from context.Width()/Height() every
    // frame, so after a resize the very next frame automatically uses the new dimensions.
    // =======================================================================
    void RenderFrame(float time) {
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();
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

        // RTV(slot) comes from the context (recreated by ResizeBuffers); DSV comes from the demo's
        // rebuilt depth target. Both now describe the same new width x height.
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_resources.DsvHandle();
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        // Dynamic viewport + scissor: ALWAYS the current back-buffer size. A resize without this
        // update would keep rendering with the old 1280x720 rectangle (debug layer: viewport or
        // scissor outside render target / depth bounds).
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width),
                                      static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.PipelineState());

        // Same animation/camera as depth_test; only the aspect ratio follows the current size.
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(width) / static_cast<float>(height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        const D3D12_VERTEX_BUFFER_VIEW vbv = m_resources.CubeVertexBufferView();
        const D3D12_INDEX_BUFFER_VIEW ibv = m_resources.CubeIndexBufferView();
        cmdList->IASetVertexBuffers(0, 1, &vbv);
        cmdList->IASetIndexBuffer(&ibv);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawIndexedInstanced(ResizeSwapchainResources::kCubeIndexCount, 1, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner
    ResizeSwapchainResources m_resources;

    // Deferred (minimized) size, if any; the swap chain is left untouched while 0x0.
    int m_pendingWidth = 0;
    int m_pendingHeight = 0;

    // --resize-test state.
    bool m_resizeTestEnabled = false;
    bool m_resizeTestDone = false;
    bool m_resizeTestFailed = false;
    int m_stage = 0;
    int m_frameInStage = 0;
    std::string m_resizeOutDir;
    std::string m_screenshotPath;
};

} // namespace demo