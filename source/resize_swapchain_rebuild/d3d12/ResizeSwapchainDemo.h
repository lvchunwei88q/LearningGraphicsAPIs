// ---------------------------------------------------------------------------
// [Resize + Swap Chain Rebuild] D3D12 示例 —— 每帧录制、Resize 路径、--resize-test
//
// 场景：depth_test 旋转立方体（共享 shaders/depth_test.hlsl 原样复用，不复制）。
// 本示例的重点是窗口客户区尺寸变化时会发生什么。
//
// ===========================================================================
// 1. Resize(width, height) 路径（手动拖拽与 --resize-test 共用同一条代码路径）
// ===========================================================================
//   手动拖拽窗口：
//     Window 在可调整大小的 GLFW 窗口上安装 Win32 子类过程。用户拖拽边框期间，
//     Windows 会持续发送 WM_SIZE；子类过程只记录待处理尺寸（m_pendingWidth/Height）。
//     WM_EXITSIZEMOVE（松开鼠标）把该尺寸提交一次作为 resize 请求；非拖拽的
//     WM_SIZE（最大化/还原）立即提交。带 SIZE_MINIMIZED（0x0）的 WM_SIZE 被忽略。
//     随后 DemoRunner 以提交的尺寸调用
//         demo.Resize(context, width, height)
//     因此拖拽过程中不会每帧重建 swap chain；拖拽期间 Windows 只是拉伸最后一帧已呈现的
//     图像，拖拽结束时才执行一次重建 —— 这正是生产引擎的做法。
//   自动化脚本（--resize-test）：
//     ConfigureResizeTest() 开启脚本化序列（下方尺寸，每个 10 帧），它直接调用同一个
//     Resize(context, width, height) 方法 —— 不会绕过它。
//
//   Resize 按顺序执行：
//     1. width <= 0 || height <= 0（最小化）：记录日志、保存待处理尺寸并返回 —— 不释放
//        也不重建任何东西；最后一个有效 swap chain 与深度缓冲保持存活。
//     2. context.Resize(width, height)：
//          a. WaitForGpu() —— 释放任何旧后台缓冲前 GPU 必须空闲；
//             在途命令列表仍引用它们，ResizeBuffers 会以
//             DXGI_ERROR_INVALID_CALL 失败，且在 GPU 使用期间释放属于释放后使用；
//          b. 释放捕获资源、RTV 堆和旧后台缓冲引用；
//          c. ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0) —— 0 表示保持缓冲数量，
//             UNKNOWN 表示保持格式，flags 0 表示保持创建标志（必须匹配 swap chain 的
//             创建标志，这里为无）；
//          d. GetBuffer() 获取新后台缓冲，重建 RTV 堆/描述符，更新
//             context.Width()/Height()；HRESULT 失败会记录日志并抛出（非零退出），
//             绝不忽略。
//     3. resources.RebuildDepthTarget(device, width, height) —— D32_FLOAT 深度缓冲及其
//        DSV 与尺寸相关，因此按新尺寸释放并重建。此处可以安全释放，因为
//        context.Resize() 已经等待过 GPU。
//     4. 后续帧从 context.Width()/Height() 计算 viewport 和 scissor，
//        并从同样的值计算投影矩阵的宽高比 —— 因此不会有陈旧的 1280x720 viewport
//        在 resize 后残留。
//
//   为什么只调整 viewport 是错的：
//     后台缓冲仍是旧的像素尺寸。Present 会把旧图像缩放到新窗口（模糊/拉伸），
//     深度缓冲尺寸仍匹配旧尺寸（深度范围与新的渲染目标不匹配），
//     调试层会报告 viewport/scissor 或深度缓冲与渲染目标不匹配。
//     swap-chain 后台缓冲本身必须通过 ResizeBuffers 重建；viewport 只是跟随新尺寸的
//     其中一块。
//
//   不重建的内容：
//     * PSO（格式/着色器/状态不依赖像素尺寸；viewport 和 scissor 是动态状态，
//       mvp 是每帧常量）。
//     * 顶点/索引缓冲和 root signature（与尺寸无关）。
//     * 深度在其整个生命周期保持在 DEPTH_WRITE；新深度缓冲以 DEPTH_WRITE 创建，
//       并每帧清为 1.0。
//
// ===========================================================================
// 2. --resize-test（自动化验证，无需人工拖拽）
// ===========================================================================
//   脚本：初始 1280x720 -> 10 帧 -> resize(960,540) -> 10 帧 ->
//         resize(1600,900) -> 10 帧 -> resize(1280,720) -> 10 帧 -> exit 0。
//   每个尺寸的第 10 帧，demo 请求一次性的后台缓冲捕获（与 --screenshot 相同路径，
//   在 Context::EndFrame 中、Present 之前），检查捕获图像确实具有新尺寸且非空
//   （self-test 像素计数），并写出 PPM resize_<W>x<H>.ppm
//   （写到 --resize-out-dir，或 --screenshot 所在目录，或当前工作目录）。日志会为 4 个
//   尺寸分别打印实际后台缓冲尺寸与 viewport。任何阶段失败都会把 ExitOk() 置 false
//   -> DemoRunner 以退出码 1 结束。
//
//   注意：--resize-test 直接调用 Resize(context, ...) 而不是走 Win32 消息循环，
//   但它进入的是 WM_SIZE/WM_EXITSIZEMOVE 触发的同一个 Resize 方法；因此两条路径
//   都由同一份重建代码覆盖。
// ---------------------------------------------------------------------------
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
    // 告诉 DemoRunner 创建可调整大小的 GLFW 窗口（只有本 demo 选择启用）。
    static constexpr bool kResizableWindow = true;

    static constexpr int kResizeTestStageCount = 4;
    static constexpr int kResizeTestFramesPerStage = 10;
    // 脚本化尺寸：初始 1280x720、960x540、1600x900，最后回到 1280x720。
    static constexpr int kResizeTestSizes[kResizeTestStageCount][2] = {
        {1280, 720}, {960, 540}, {1600, 900}, {1280, 720},
    };

    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
        LOG_INFO("[resize] initial back buffers %ux%u, viewport %ux%u", context.Width(),
                 context.Height(), context.Width(), context.Height());
    }

    // 可选的 DemoRunner 钩子：接收解析后的命令行选项。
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

    // 唯一的 Resize 入口：DemoRunner 对提交的 WM_SIZE/WM_EXITSIZEMOVE 请求调用它，
    // --resize-test 脚本对它内部的尺寸切换也调用它。
    void Resize(d3d12::Context& context, int width, int height) {
        if (width <= 0 || height <= 0) {
            // 最小化 / 零客户区：绝不触碰 swap chain、后台缓冲或深度目标。
            // 记住待处理尺寸，等待下一次有效 resize。
            m_pendingWidth = width;
            m_pendingHeight = height;
            LOG_INFO("[resize] request %dx%d (minimized/zero size): deferred, keeping swap chain %ux%u and depth %ux%u",
                     width, height, context.Width(), context.Height(), context.Width(),
                     context.Height());
            return;
        }
        m_pendingWidth = 0;
        m_pendingHeight = 0;

        // 1) Context：WaitForGpu + 释放 RTV/后台缓冲 + ResizeBuffers + 新后台缓冲/RTV。
        const bool rebuilt = context.Resize(static_cast<UINT>(width), static_cast<UINT>(height));
        if (!rebuilt) {
            return; // same size (or context refused): nothing depends on a rebuild
        }

        // 2) demo 拥有的尺寸相关资源：深度缓冲 + DSV。此时安全：context.Resize()
        //    内部的 WaitForGpu() 已保证没有在途 GPU 工作会触碰旧深度。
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

    // 退出时由 DemoRunner 在 WaitForGpu() 之后调用。
    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

    // --resize-test 使用的可选 DemoRunner 钩子。
    bool IsFinished() const { return m_resizeTestEnabled && m_resizeTestDone; }
    bool ExitOk() const { return !m_resizeTestFailed; }

private:
    // =======================================================================
    // --resize-test 状态机：每个尺寸 10 帧，第 10 帧捕获 + 验证 + 写 PPM，
    // 然后调用 Resize() 切到下一个脚本尺寸。
    // =======================================================================
    void StepResizeTest(d3d12::Context& context, const common::FrameInfo& info) {
        ++m_frameInStage;
        const bool lastFrameOfStage = (m_frameInStage >= kResizeTestFramesPerStage);
        if (lastFrameOfStage) {
            // 为这一帧准备一次性捕获：EndFrame 在命令列表执行完、Present 之前，
            // 以当前（已 resize 的）尺寸读取后台缓冲。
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
        // 与 common::DemoRunner 的 self-test 相同标准：角落像素为清屏色，
        // 统计通道差之和超过 UNORM 舍入阈值的像素。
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
        // 没有显式 out dir 但 --screenshot 指向某处时，把各尺寸 PPM 放到
        // 该截图旁边，而不是工作目录。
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
    // 正常的每帧录制：把 depth_test 立方体画进当前后台缓冲。
    // Viewport、scissor 和投影宽高比每帧都从 context.Width()/Height() 推导，
    // 因此 resize 之后下一帧自动使用新尺寸。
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

        // RTV(slot) 来自 context（由 ResizeBuffers 重建）；DSV 来自 demo 重建后的
        // 深度目标。现在两者描述的宽度 x 高度一致。
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_resources.DsvHandle();
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        // 动态 viewport + scissor：始终使用当前后台缓冲尺寸。resize 后若不更新，
        // 就会继续用旧的 1280x720 矩形渲染（调试层：viewport 或
        // scissor 超出渲染目标 / 深度范围）。
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width),
                                      static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        cmdList->SetPipelineState(m_resources.PipelineState());

        // 与 depth_test 相同的动画/相机；只有宽高比跟随当前尺寸。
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

    // 延迟（最小化）尺寸，如果有的话；为 0x0 期间 swap chain 保持不动。
    int m_pendingWidth = 0;
    int m_pendingHeight = 0;

    // --resize-test 状态。
    bool m_resizeTestEnabled = false;
    bool m_resizeTestDone = false;
    bool m_resizeTestFailed = false;
    int m_stage = 0;
    int m_frameInStage = 0;
    std::string m_resizeOutDir;
    std::string m_screenshotPath;
};

} // namespace demo