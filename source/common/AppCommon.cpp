#include "AppCommon.h"

#include <cstdlib>
#include <cstring>

namespace common {

AppOptions ParseCommandLine(int argc, char** argv) {
    AppOptions options;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strncmp(arg, "--frames=", 9) == 0) {
            options.frames = std::atoi(arg + 9);
        } else if (std::strcmp(arg, "--frames") == 0 && i + 1 < argc) {
            options.frames = std::atoi(argv[++i]);
        } else if (std::strncmp(arg, "--screenshot=", 13) == 0) {
            options.screenshotPath = arg + 13;
        } else if (std::strcmp(arg, "--screenshot") == 0 && i + 1 < argc) {
            options.screenshotPath = argv[++i];
        } else if (std::strcmp(arg, "--self-test") == 0) {
            options.selfTest = true;
        } else if (std::strncmp(arg, "--freeze-time=", 14) == 0) {
            options.freezeTime = static_cast<float>(std::atof(arg + 14));
            options.hasFreezeTime = true;
        } else if (std::strcmp(arg, "--freeze-time") == 0 && i + 1 < argc) {
            options.freezeTime = static_cast<float>(std::atof(argv[++i]));
            options.hasFreezeTime = true;
        } else if (std::strcmp(arg, "--resize-test") == 0) {
            options.resizeTest = true;
        } else if (std::strncmp(arg, "--resize-out-dir=", 17) == 0) {
            options.resizeOutDir = arg + 17;
        } else if (std::strcmp(arg, "--resize-out-dir") == 0 && i + 1 < argc) {
            options.resizeOutDir = argv[++i];
        } else if (std::strcmp(arg, "--expect-failure") == 0) {
            options.expectFailure = true;
        }
    }
    return options;
}

bool ShouldQuit(const AppOptions& options, int renderedFrames, const Window& window) {
    if (window.ShouldClose()) {
        return true;
    }
    if (options.frames > 0 && renderedFrames >= options.frames) {
        return true;
    }
    return false;
}

} // namespace common