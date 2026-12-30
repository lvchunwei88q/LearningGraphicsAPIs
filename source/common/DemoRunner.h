// ---------------------------------------------------------------------------
// DemoRunner：所有示例共用的「主循环」骨架。
//
// 每个图形 demo 的骨架都一样：解析命令行、创建窗口和后端 context、跑帧循环、等 GPU、
// 释放资源、报告异常。只有中间真正有意思的部分不同，所以 RunDemo<Context, Demo> 负责其余一切：
//
//   - AppOptions 解析和 --frames 帧数上限
//   - Window + Context 的创建与关闭（Context 是 d3d12::Context 或 vk::Context）
//   - 计时（FrameInfo::time 就是 demo 之前用的 glfwGetTime() 时钟，或者固定的
//     --freeze-time 值配合 deltaTime = 0，用于可复现的跨后端截图）
//   - 等 GPU + 在支持的后端上排空调试消息
//   - 异常处理并记录 ERROR
//   - 可选的 --screenshot <out.ppm> / --self-test，通过 Context::CaptureBackBuffer 实现
//     （RequestCapture() 只在循环的最后一帧启用）
//
// 一个 demo 类实现三个方法即可（这是编译期契约，不是虚基类，因为各后端 Context 不同、
// RunDemo 是按它模板化的）：
//
//   void Init(Context& context);
//   void DrawFrame(Context& context, const FrameInfo& info);
//   void Shutdown(Context& context);
//
// 这样一来，demo 的 main.cpp 就只剩一次 RunDemo 调用加一个标题字符串。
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

// 把紧密排布的 RGBA8 帧写成二进制 PPM（P6）文件。
// PPM 不需要任何图像库：一小段文本头之后每像素 3 字节（R,G,B），
// 这样 demo 保持零依赖，又能被常见工具查看。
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

// 通用的 --self-test 检查：角上的像素代表清屏色（每个 demo 都会先把整个目标清一遍），
// 所以只有至少有一个像素明显不同于它时这一帧才算通过，也就是 demo 真的画了东西。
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
        // 小阈值容忍 UNORM 的舍入误差，同时仍能抓住空白帧。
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

        // 声明顺序关系到异常安全：window -> context -> demo，
        // 这样一旦某处抛异常，demo 先于 context 销毁，context 又先于 window 销毁
        // （Vulkan 的 surface 销毁顺序依赖这一点）。
        // demo 可以通过声明 `static constexpr bool kResizableWindow = true;` 启用可缩放窗口
        // （resize_swapchain_rebuild 就是这么做的）。其他示例保持固定大小窗口。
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
        context.Init(window); // 两个后端现在都接受 Window&

        Demo demo;
        demo.Init(context);

        // 可选的自定义缩放测试配置钩子（只有 resize_swapchain_rebuild 实现）：
        // 让 DemoRunner 能把解析出来的 --resize-test / --resize-out-dir / --screenshot 选项
        // 传给 demo，而不用改动其他 demo 都实现的三方法契约。
        if constexpr (requires(Demo& d) {
                          d.ConfigureResizeTest(true, std::string(), std::string());
                      }) {
            demo.ConfigureResizeTest(options.resizeTest, options.resizeOutDir,
                                     options.screenshotPath);
        }

        // 可选的 expect-failure 钩子（只有 compute_buffer_readback 实现）：把解析出来的
        // --expect-failure 标志交给 demo。它在第一次 DrawFrame 之前调用，而
        // compute_buffer_readback 正是在那时录制它的一次性 compute/回读校验流程，所以可以
        // 通知着色器在负向对照里故意注入最后一个元素的错误。
        if constexpr (requires(Demo& d) { d.ConfigureExpectFailure(true); }) {
            demo.ConfigureExpectFailure(options.expectFailure);
        }

        // --screenshot / --self-test 需要一份 CPU 可读的最后一帧副本。
        // RequestCapture() 在循环内部启用，而且只在这一帧最终成为最后一帧时才启用
        // （达到帧数上限，或者窗口在 PollEvents 期间请求关闭）。之前的所有帧都留在正常的
        // 快路径上——在 Vulkan 上，被截图的帧要多一次队列提交、信号量交接和 GPU 等待，
        // 每帧都做代价太高。
        // 拷贝本身仍然发生在 EndFrame 内部、Present 之前，因为交换链图像在 present 之后
        // 就不能再读了。
        const bool needCapture = !options.screenshotPath.empty() || options.selfTest;
        if (needCapture) {
            if constexpr (!requires(Context& c) { c.RequestCapture(); }) {
                LOG_ERROR("--screenshot/--self-test requested, but this backend has no RequestCapture()");
                return 1;
            }
        }

        if (options.hasFreezeTime) {
            // 打印在日志里，方便脚本化对比时确认两个后端用的是同一相位。
            LOG_INFO("Time frozen at %g s", static_cast<double>(options.freezeTime));
        }

        int rendered = 0;
        float lastTime = 0.0f;
        LOG_INFO("Rendering started: ESC / close the window to exit%s",
                 options.frames > 0 ? " (frame-limited mode)" : "");
        while (!ShouldQuit(options, rendered, window)) {
            window.PollEvents();

            // 分发已提交的 WM_SIZE/WM_EXITSIZEMOVE 缩放请求（仅可缩放的 demo）。
            // demo.Resize(context, width, height) 和 --resize-test 脚本内部调用的是同一个入口，
            // 所以手动拖动和自动化测试走同一条代码路径。
            if constexpr (requires(Demo& d, Context& c, int w, int h) {
                              d.Resize(c, w, h);
                          }) {
                int resizeWidth = 0;
                int resizeHeight = 0;
                while (window.ConsumeResizeRequest(resizeWidth, resizeHeight)) {
                    demo.Resize(context, resizeWidth, resizeHeight);
                }
            }

            // 当这一帧恰好达到 --frames 上限（rendered + 1 == frames），或者窗口在上面
            // PollEvents 期间收到了关闭请求（关闭按钮 / ESC）时，这一帧就是循环执行的最后一帧。
            // 只给它启用截图；之前的每一帧都跳过，而 ShouldQuit() 会在这一帧之后立刻结束循环。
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
            // 冻结的时钟永远不前进，所以每一帧的 deltaTime 都是 0（不只是第一帧）。
            info.deltaTime = options.hasFreezeTime
                                 ? 0.0f
                                 : ((rendered == 0) ? 0.0f : (now - lastTime));
            lastTime = now;

            demo.DrawFrame(context, info);
            ++rendered;

            // 可选的提前结束钩子：--resize-test 在最后一个脚本尺寸渲染并校验完毕后自己退出
            // （没实现 IsFinished() 的 demo 和以前一样跑满 --frames 或等窗口关闭）。
            if constexpr (requires(Demo& d) { d.IsFinished(); }) {
                if (demo.IsFinished()) {
                    break;
                }
            }
        }

        // 两个后端统一的关闭顺序：先让 GPU 空闲（这样 demo 可以安全销毁管线/缓冲），
        // 再让 demo 释放自己的资源。
        if constexpr (requires(Context& c) { c.WaitForGpu(); }) {
            context.WaitForGpu();
        } else {
            context.WaitIdle();
        }
        if constexpr (requires(Context& c) { c.DrainDebugMessages(); }) {
            context.DrainDebugMessages(); // D3D12 调试层消息（Vulkan 上为空操作）
        }
        demo.Shutdown(context);
        // 两个后端用同样的措辞（D3D12 的 demo 在重构之前就是这么写的），这样逐行基线检查
        // 不用为某个后端单独开特例。
        LOG_INFO("Rendered %d frames in total", rendered);

        bool ok = true;
        // 可选的 demo 级通过/失败钩子：resize 示例报告每个脚本尺寸是否通过了自己的回读自检；
        // 失败会转成非零退出码。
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
        // 释放日志放在这里（不是放在每个 Context::Shutdown 里面），这样收尾是对称的：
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