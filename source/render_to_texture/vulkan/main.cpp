// Vulkan render_to_texture entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; the example code is next to this file:
//   RenderToTextureResources.h — one-time creation (offscreen pass/targets, cube buffers, sampler, descriptors, pipelines)
//   RenderToTextureDemo.h      — per-frame two-pass recording (cube -> offscreen, barrier, fullscreen present, barrier)
#include <volk.h>

#include "VkContext.h"
#include "RenderToTextureDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::RenderToTextureDemo>(argc, argv, "Vulkan Render To Texture");
}