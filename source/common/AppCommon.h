// 所有 demo 共用的「应用骨架」：命令行解析 + 退出条件 + 每帧信息。
// 帧循环本身在 DemoRunner.h 里；这个头文件只放它需要的小部件。
#pragma once

#include "Window.h"

#include <cstdint>
#include <string>

namespace common {

struct AppOptions {
    int frames = 0; // 0 = 一直运行到窗口关闭；>0 = 渲染这么多帧后自动退出（方便脚本化验证）

    // --screenshot <path>：最后一帧渲染完后，把后台缓冲回读到 CPU 并存成二进制 PPM（P6）。
    // 空 = 不截图。像素格式固定为 RGBA8，原点在左上角（见 Context::CaptureBackBuffer）。
    std::string screenshotPath;

    // --self-test：回读最后一帧，检查画面里确实画出了非清屏色的内容。
    // 用于脚本检查：退出码 0 = 通过，1 = 失败（同时在日志里报 ERROR）。
    bool selfTest = false;

    // --freeze-time <秒>：每一帧都用同一个固定时间（FrameInfo::time == freezeTime，
    // deltaTime == 0）而不是 glfwGetTime()，让动画停在一个可复现的相位上。
    // 这样 D3D12 和 Vulkan 的截图才能逐像素直接对比。
    // hasFreezeTime 用来区分 0.0 秒（"--freeze-time 0"）和默认值（不冻结）。
    bool hasFreezeTime = false;
    float freezeTime = 0.0f;

    // --resize-test：供 resize_swapchain_rebuild 使用。不用等用户拖窗口边框，
    // demo 自己跑一段脚本化的缩放序列（1280x720 跑 10 帧，缩到 960x540 跑 10 帧，
    // 缩到 1600x900 跑 10 帧，再回到 1280x720 跑 10 帧），走的是和
    // WM_SIZE/WM_EXITSIZEMOVE 相同的 Resize() 路径，然后自动退出。每个尺寸
    // 都会做一次回读自检（可选地写一张 PPM 截图，见 resizeOutDir）。
    bool resizeTest = false;

    // --resize-out-dir <dir>：--resize-test 写出的各尺寸 PPM 存放目录。空表示当前工作目录。
    // 文件名格式为 resize_<宽>x<高>.ppm（例如 resize_960x540.ppm）。
    // 不实现 --resize-test 的 demo 会忽略此项。
    std::string resizeOutDir;

    // --expect-failure：供 compute_buffer_readback 做负向对照。compute 着色器会故意
    // 漏掉最后一个元素上的 +1；demo 的 GPU->CPU 回读校验必须报告这个不一致并以非零
    // 退出码退出，证明自检不是写死的 PASS。不实现 ConfigureExpectFailure() 的 demo 会忽略此项。
    bool expectFailure = false;
};

// 一个 demo 在绘制某一帧时可能需要的全部信息。
// 字段故意做成后端无关的，保证 D3D12 和 Vulkan 的 demo 拿到同样的值。
struct FrameInfo {
    std::uint32_t frameIndex = 0; // 本帧的 0 起始序号（已经渲染过的帧数）
    float time = 0.0f;            // GLFW 时钟（glfwGetTime()）的秒数，或冻结时的固定 --freeze-time 值；两个后端完全一致，动画逐像素对得上
    float deltaTime = 0.0f;       // 距上一帧的秒数（第一帧为 0，--freeze-time 时恒为 0；适合做与帧率无关的运动）
};

// 同时支持 `--frames 120` 与 `--frames=120`、`--screenshot out.ppm` 与 `--screenshot=out.ppm`、
// `--freeze-time 0.723` 与 `--freeze-time=0.723`、`--self-test` 以及 `--expect-failure`。
AppOptions ParseCommandLine(int argc, char** argv);

// 用户关闭窗口 / 按下 ESC / 达到帧数上限 -> 该离开主循环了
bool ShouldQuit(const AppOptions& options, int renderedFrames, const Window& window);

} // namespace common