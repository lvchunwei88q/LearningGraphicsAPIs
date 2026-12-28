// Vulkan instancing entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; the example code is next to this file:
//   InstancingResources.h — one-time creation (render pass, depth, cube buffers, 125 instances, pipeline)
//   InstancingDemo.h      — per-frame constants update and command recording
#include <volk.h>

#include "VkContext.h"
#include "InstancingDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::InstancingDemo>(argc, argv, "Vulkan Instancing");
}