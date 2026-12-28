// Vulkan depth test entry point.
// All shared scaffolding (command line, window, context, frame loop, timing, exceptions) lives in
// common/DemoRunner.h; the example itself lives in DepthTestDemo.h next to this file.
#include <volk.h>

#include "VkContext.h"
#include "DepthTestDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::DepthTestDemo>(argc, argv, "Vulkan Depth Test");
}