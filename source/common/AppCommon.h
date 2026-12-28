// "Application skeleton" shared by both demos: command-line parsing + exit condition.
// Every main.cpp would otherwise repeat this, so it is factored out.
#pragma once

#include "Window.h"

namespace common {

struct AppOptions {
    int frames = 0; // 0 = run until the window is closed; >0 = exit automatically after rendering this many frames (handy for scripted verification)
};

// Supports both `--frames 120` and `--frames=120`
AppOptions ParseCommandLine(int argc, char** argv);

// User closed the window / pressed ESC / frame limit reached -> time to leave the main loop
bool ShouldQuit(const AppOptions& options, int renderedFrames, const Window& window);

} // namespace common