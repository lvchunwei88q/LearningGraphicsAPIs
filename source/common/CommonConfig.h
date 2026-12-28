// Constants shared by both backends. Each value is written only once here so both demos draw the same image.
#pragma once

#include <cstdint>

namespace common {

inline constexpr int kWindowWidth = 1280;
inline constexpr int kWindowHeight = 720;

// How many frames the CPU may run ahead of the GPU (double buffering). On D3D12 this is the number of
// "frame slots"; on Vulkan it also determines the number of command buffers / imageAvailable semaphores / fences.
inline constexpr uint32_t kFramesInFlight = 2;

// Black clear color
inline constexpr float kClearColor[4] = {0.00f, 0.00f, 0.00f, 1.0f};

} // namespace common