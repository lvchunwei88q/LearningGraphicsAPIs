// 两个后端共用的常量。数值只在这里写一次，两个 demo 的画面才对得上
#pragma once

#include <cstdint>

namespace common {

inline constexpr int kWindowWidth = 1280;
inline constexpr int kWindowHeight = 720;

// CPU 允许领先 GPU 几帧（双缓冲）。D3D12 里是"帧槽"数量，
// Vulkan 里同时决定命令缓冲 / imageAvailable 信号量 / 围栏的数量
inline constexpr uint32_t kFramesInFlight = 2;

// 深紫黑清屏色
inline constexpr float kClearColor[4] = {0.06f, 0.05f, 0.10f, 1.0f};

} // namespace common
