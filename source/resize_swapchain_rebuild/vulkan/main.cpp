// Vulkan resize_swapchain_rebuild entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code lives in ResizeSwapchainDemo.h next to this file.
#include <volk.h>

#include "VkContext.h"
#include "ResizeSwapchainDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ResizeSwapchainDemo>(argc, argv, "Vulkan Resize Swap Chain Rebuild");
}