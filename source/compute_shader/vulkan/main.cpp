// Vulkan compute_shader entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; the example code is next to this file:
//   ComputeShaderResources.h — one-time creation (storage/sampled image, sampler, compute + present sets, pipelines)
//   ComputeShaderDemo.h      — per-frame recording (dispatch -> barrier -> fullscreen present -> barrier)
#include <volk.h>

#include "VkContext.h"
#include "ComputeShaderDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ComputeShaderDemo>(argc, argv, "Vulkan Compute Shader");
}