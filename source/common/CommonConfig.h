// 两个后端共用的常量。每个值只在这里写一次，保证两个 demo 画出来的画面一致。
#pragma once

#include <cstdint>

namespace common {

inline constexpr int kWindowWidth = 1280;
inline constexpr int kWindowHeight = 720;

// CPU 最多能领先 GPU 多少帧（双缓冲）。D3D12 上就是「帧槽」数量；
// Vulkan 上它还决定命令缓冲 / imageAvailable 信号量 / fence 的数量。
inline constexpr uint32_t kFramesInFlight = 2;

// 黑色清屏色
inline constexpr float kClearColor[4] = {0.00f, 0.00f, 0.00f, 1.0f};

} // namespace common