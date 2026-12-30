// Vulkan resize_swapchain_rebuild 入口点。
// 公共骨架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）位于
// common/DemoRunner.h；本示例的代码就在同目录的 ResizeSwapchainDemo.h 里。
#include <volk.h>

#include "VkContext.h"
#include "ResizeSwapchainDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ResizeSwapchainDemo>(argc, argv, "Vulkan Resize Swap Chain Rebuild");
}