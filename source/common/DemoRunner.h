// ---------------------------------------------------------------------------
// DemoRunner: the shared "main loop" scaffolding for every example.
//
// Every graphics demo has the same skeleton: parse the command line, create the
// window and the backend context, run a frame loop, wait for the GPU, release
// resources and report exceptions. Only the interesting part in the middle is
// different, so RunDemo<Context, Demo> owns the rest:
//
//   - AppOptions parsing and the --frames limit
//   - Window + Context creation and shutdown (Context is d3d12::Context or vk::Context)
//   - timing (FrameInfo::time is the same glfwGetTime() clock the demos used before, or the fixed
//     --freeze-time value with deltaTime = 0 for reproducible cross-backend screenshots)
//   - waiting for the GPU + draining debug messages when the backend supports it
//   - exception handling with ERROR logging
//   - optional --screenshot <out.ppm> / --self-test through Context::CaptureBackBuffer
//     (RequestCapture() is armed only on the final frame of the loop)
//
// A demo class implements three methods (a compile-time contract, not a virtual
// base class, because Context differs per backend and RunDemo is templated on it):
//
//   void Init(Context& context);
//   void DrawFrame(Context& context, const FrameInfo& info);
//   void Shutdown(Context& context);
//
// With that, a demo's main.cpp is just one RunDemo call plus its title string.
// ---------------------------------------------------------------------------
#pragma once

#include "AppCommon.h"
#include "CommonConfig.h"
#include "Log.h"
#include "Window.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace common {

namespace detail {

// Writes a tightly packed RGBA8 frame as a binary PPM (P6) file.
// PPM needs no image library: 3 bytes per pixel (R,G,B) after a tiny text header,
// which keeps the demo dependency-free while still being viewable by common tools.
inline bool WritePpm(const std::string& path, const std::vector<std::uint8_t>& rgba,
                     std::uint32_t width, std::uint32_t height) {
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }

    char header[64];
    const int headerLength =
        std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n", width, height);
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
    return out.good();
}

// Generic --self-test check: the corner pixel stands in for the clear color
// (every demo clears the whole target first), so the frame passes only if at
// least one pixel differs noticeably from it, i.e. the demo actually drew something.
inline bool FrameHasDrawnContent(const std::vector<std::uint8_t>& rgba,
                                 std::uint32_t width, std::uint32_t height,
                                 std::size_t& differingPixels) {
    differingPixels = 0;
    if (width == 0 || height == 0 ||
        rgba.size() != static_cast<std::size_t>(width) * height * 4) {
        return false;
    }

    const int backgroundR = rgba[0];
    const int backgroundG = rgba[1];
    const int backgroundB = rgba[2];
    const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
    for (std::size_t i = 0; i < pixelCount; ++i) {
        const int dr = std::abs(static_cast<int>(rgba[i * 4 + 0]) - backgroundR);
        const int dg = std::abs(static_cast<int>(rgba[i * 4 + 1]) - backgroundG);
        const int db = std::abs(static_cast<int>(rgba[i * 4 + 2]) - backgroundB);
        // Small threshold tolerates UNORM rounding while still catching a blank frame.
        if (dr + dg + db > 24) {
            ++differingPixels;
        }
    }
    return differingPixels > 0;
}

} // namespace detail

template <class Context, class Demo>
int RunDemo(int argc, char** argv, const char* title) {
    try {
        const AppOptions options = ParseCommandLine(argc, argv);

        // Declaration order matters for exception safety: window -> context -> demo,
        // so if something throws, the demo is destroyed before the context and the
        // context before the window (Vulkan's surface/destroy order depends on it).
        // A demo may opt into a resizable window by declaring `static constexpr bool kResizableWindow = true;`
        // (resize_swapchain_rebuild does). All other examples keep the fixed-size window.
        constexpr bool kWindowResizable = [] {
            if constexpr (requires { Demo::kResizableWindow; }) {
                return Demo::kResizableWindow;
            } else {
                return false;
            }
        }();
        Window window;
        window.Create(kWindowWidth, kWindowHeight, title, kWindowResizable);

        Context context;
        context.Init(window); // both backends accept Window& now

        Demo demo;
        demo.Init(context);

        // Optional resize-test configuration hook (only resize_swapchain_rebuild implements it):
        // lets DemoRunner pass the parsed --resize-test / --resize-out-dir / --screenshot options to
        // the demo without changing the three-method contract every other demo implements.
        if constexpr (requires(Demo& d) {
                          d.ConfigureResizeTest(true, std::string(), std::string());
                      }) {
            demo.ConfigureResizeTest(options.resizeTest, options.resizeOutDir,
                                     options.screenshotPath);
        }

        // Optional expect-failure hook (only compute_buffer_readback implements it): hands the
        // parsed --expect-failure flag to the demo. It is called before the first DrawFrame, which
        // is when compute_buffer_readback records its one-shot compute/readback validation pass, so
        // the shader can be told to inject the deliberate last-element fault in the negative control.
        if constexpr (requires(Demo& d) { d.ConfigureExpectFailure(true); }) {
            demo.ConfigureExpectFailure(options.expectFailure);
        }

        // --screenshot / --self-test need a CPU-readable copy of the last frame.
        // RequestCapture() is armed inside the loop, and ONLY on the frame that turns out to be the
        // final one (frame limit reached, or the window asked to close during PollEvents). All earlier
        // frames then stay on the normal fast path — on Vulkan a captured frame costs an extra queue
        // submit, semaphore handoff and GPU wait, which is far too expensive to do every frame.
        // The copy itself still happens inside EndFrame before Present, because a swap chain image
        // must not be read after it has been presented.
        const bool needCapture = !options.screenshotPath.empty() || options.selfTest;
        if (needCapture) {
            if constexpr (!requires(Context& c) { c.RequestCapture(); }) {
                LOG_ERROR("--screenshot/--self-test requested, but this backend has no RequestCapture()");
                return 1;
            }
        }

        if (options.hasFreezeTime) {
            // Visible in the log so scripted comparisons can confirm both backends used the same phase.
            LOG_INFO("Time frozen at %g s", static_cast<double>(options.freezeTime));
        }

        int rendered = 0;
        float lastTime = 0.0f;
        LOG_INFO("Rendering started: ESC / close the window to exit%s",
                 options.frames > 0 ? " (frame-limited mode)" : "");
        while (!ShouldQuit(options, rendered, window)) {
            window.PollEvents();

            // Deliver committed WM_SIZE/WM_EXITSIZEMOVE resize requests (resizable demos only).
            // demo.Resize(context, width, height) is the same entry point the --resize-test script
            // calls internally, so manual dragging and the automated test take one code path.
            if constexpr (requires(Demo& d, Context& c, int w, int h) {
                              d.Resize(c, w, h);
                          }) {
                int resizeWidth = 0;
                int resizeHeight = 0;
                while (window.ConsumeResizeRequest(resizeWidth, resizeHeight)) {
                    demo.Resize(context, resizeWidth, resizeHeight);
                }
            }

            // This frame is the last one the loop will execute when either the --frames limit is
            // reached with it (rendered + 1 == frames) or the window got its close request (close
            // button / ESC) during PollEvents above. Arm capture for it alone; every earlier frame
            // was skipped, and ShouldQuit() will end the loop right after this frame.
            const bool lastFrame =
                (options.frames > 0 && rendered + 1 >= options.frames) || window.ShouldClose();
            if (needCapture && lastFrame) {
                if constexpr (requires(Context& c) { c.RequestCapture(); }) {
                    context.RequestCapture();
                }
            }

            const float now = options.hasFreezeTime ? options.freezeTime
                                                    : static_cast<float>(glfwGetTime());
            FrameInfo info;
            info.frameIndex = static_cast<std::uint32_t>(rendered);
            info.time = now;
            // A frozen clock never advances, so deltaTime is 0 on every frame (not just the first).
            info.deltaTime = options.hasFreezeTime
                                 ? 0.0f
                                 : ((rendered == 0) ? 0.0f : (now - lastTime));
            lastTime = now;

            demo.DrawFrame(context, info);
            ++rendered;

            // Optional early-finish hook: --resize-test exits by itself after its last scripted
            // size has been rendered and verified (demos without IsFinished() run until
            // --frames / window close as before).
            if constexpr (requires(Demo& d) { d.IsFinished(); }) {
                if (demo.IsFinished()) {
                    break;
                }
            }
        }

        // Uniform shutdown order for both backends: make the GPU idle first (so the demo can
        // safely destroy pipelines/buffers), then let the demo release its own resources.
        if constexpr (requires(Context& c) { c.WaitForGpu(); }) {
            context.WaitForGpu();
        } else {
            context.WaitIdle();
        }
        if constexpr (requires(Context& c) { c.DrainDebugMessages(); }) {
            context.DrainDebugMessages(); // D3D12 debug layer messages (no-op on Vulkan)
        }
        demo.Shutdown(context);
        // Same wording on both backends (the D3D12 demos used this before the refactor), so line-by-line
        // baseline checks do not have to special-case the backend.
        LOG_INFO("Rendered %d frames in total", rendered);

        bool ok = true;
        // Optional demo-level pass/fail hook: the resize demo reports whether every scripted size
        // passed its own readback self-test; a failure turns into a non-zero exit code.
        if constexpr (requires(Demo& d) { d.ExitOk(); }) {
            if (!demo.ExitOk()) {
                ok = false;
            }
        }
        if (needCapture) {
            if constexpr (requires(Context& c, std::vector<std::uint8_t>& pixels,
                                   std::uint32_t& w, std::uint32_t& h) {
                              c.CaptureBackBuffer(pixels, w, h);
                          }) {
                std::vector<std::uint8_t> pixels;
                std::uint32_t width = 0;
                std::uint32_t height = 0;
                if (!context.CaptureBackBuffer(pixels, width, height)) {
                    LOG_ERROR("Frame capture failed: no frame was captured");
                    ok = false;
                } else {
                    if (!options.screenshotPath.empty()) {
                        if (!detail::WritePpm(options.screenshotPath, pixels, width, height)) {
                            LOG_ERROR("Failed to write screenshot: %s", options.screenshotPath.c_str());
                            ok = false;
                        } else {
                            LOG_INFO("Screenshot saved: %s (%ux%u, PPM P6 RGBA->RGB)",
                                     options.screenshotPath.c_str(), width, height);
                        }
                    }
                    if (options.selfTest) {
                        std::size_t differingPixels = 0;
                        if (detail::FrameHasDrawnContent(pixels, width, height, differingPixels)) {
                            LOG_INFO("[self-test] PASS: %zu pixels differ from the clear color",
                                     differingPixels);
                        } else {
                            LOG_ERROR("[self-test] FAIL: frame is empty or capture dimensions are invalid");
                            ok = false;
                        }
                    }
                }
            } else {
                LOG_ERROR("--screenshot/--self-test requested, but this backend has no CaptureBackBuffer()");
                ok = false;
            }
        }

        context.Shutdown();
        // Release log lives here (not inside each Context::Shutdown) so the ending is symmetric:
        //   [INFO] Rendered <N> frames in total
        //   [INFO] <D3D12|Vulkan> resources released
        LOG_INFO("%s resources released", Context::kBackendName);
        return ok ? 0 : 1;
    } catch (const std::exception& e) {
        LOG_ERROR("Exiting with exception: %s", e.what());
        return 1;
    }
}

} // namespace common