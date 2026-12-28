// Vulkan has no exceptions and relies entirely on VkResult return values.
// Here we uniformly "throw on failure", so the style mirrors D3D12's HR()
#pragma once

#include <volk.h>

#include <cstdio>
#include <stdexcept>

namespace vk {

inline void Check(VkResult result, const char* expression) {
    if (result == VK_SUCCESS) {
        return;
    }
    char buffer[512];
    std::snprintf(buffer, sizeof(buffer), "Vulkan call failed (VkResult=%d): %s",
                  static_cast<int>(result), expression);
    throw std::runtime_error(buffer);
}

} // namespace vk

// Usage: VK_CHECK(vkCreateDevice(...));
#define VK_CHECK(call) ::vk::Check((call), #call)