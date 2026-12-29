// Vulkan resource_states entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   ResourceStatesResources.h — one-time setup (scene render pass, offscreen/copyTarget/depth images + views, sampler, display/compute descriptor sets, 3 pipelines, cube buffers)
//   ResourceStatesDemo.h      — per-frame recording: scene -> [STATE 1] display 1 -> [STATE 2] copy -> [STATE 3] compute UAV -> [STATE 4] display 2 -> [STATE 5]
#include <volk.h>

#include "VkContext.h"
#include "ResourceStatesDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ResourceStatesDemo>(argc, argv, "Vulkan Resource States");
}