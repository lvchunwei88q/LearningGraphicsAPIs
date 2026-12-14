// 两个 demo 共用的"应用骨架"：命令行解析 + 退出条件
// 本来每个 main.cpp 里都要写一遍，抽出来免得重复
#pragma once

#include "Window.h"

namespace common {

struct AppOptions {
    int frames = 0; // 0 = 一直跑到关窗；>0 = 渲染够这么多帧就自动退出（方便脚本验证）
};

// 支持 `--frames 120` 和 `--frames=120`
AppOptions ParseCommandLine(int argc, char** argv);

// 用户关窗 / 按 ESC / 帧数到上限 → 该退出主循环了
bool ShouldQuit(const AppOptions& options, int renderedFrames, const Window& window);

} // namespace common
