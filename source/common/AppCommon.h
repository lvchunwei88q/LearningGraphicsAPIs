// "Application skeleton" shared by every demo: command-line parsing + exit condition + per-frame info.
// The frame loop itself lives in DemoRunner.h; this header only holds the small pieces it needs.
#pragma once

#include "Window.h"

#include <cstdint>
#include <string>

namespace common {

struct AppOptions {
    int frames = 0; // 0 = run until the window is closed; >0 = exit automatically after rendering this many frames (handy for scripted verification)

    // --screenshot <path>: after the last frame, read the back buffer back to the CPU and save it as a binary PPM (P6).
    // Empty = no screenshot. The pixel format is always RGBA8 with origin at the top-left (see Context::CaptureBackBuffer).
    std::string screenshotPath;

    // --self-test: read the last frame back and verify that something other than the clear color was drawn.
    // Meant for scripted checks: exit code 0 = pass, 1 = fail (also reported as ERROR in the log).
    bool selfTest = false;
};

// Everything a demo may want to know about the frame it is about to draw.
// The fields are deliberately backend-neutral so D3D12 and Vulkan demos receive the same values.
struct FrameInfo {
    std::uint32_t frameIndex = 0; // 0-based index of this frame (number of frames already rendered)
    float time = 0.0f;            // seconds on the GLFW clock (glfwGetTime()); kept identical to the pre-refactor demos so animations match pixel for pixel
    float deltaTime = 0.0f;       // seconds since the previous frame (0 on the very first frame; useful for frame-rate independent motion)
};

// Supports `--frames 120` and `--frames=120`, `--screenshot out.ppm` and `--screenshot=out.ppm`, and `--self-test`.
AppOptions ParseCommandLine(int argc, char** argv);

// User closed the window / pressed ESC / frame limit reached -> time to leave the main loop
bool ShouldQuit(const AppOptions& options, int renderedFrames, const Window& window);

} // namespace common