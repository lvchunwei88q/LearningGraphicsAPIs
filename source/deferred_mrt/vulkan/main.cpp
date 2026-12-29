// Vulkan deferred_mrt entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   DeferredMrtResources.h — one-time setup (G-buffer render pass + albedo/normal/depth images, sampler, lighting descriptor set, both pipelines, cube buffers)
//   DeferredMrtDemo.h      — per-frame recording: pass 1 cube -> G-buffer MRTs + depth, pass 2 fullscreen lighting/depth visualization -> back buffer
#include <volk.h>

#include "VkContext.h"
#include "DeferredMrtDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::DeferredMrtDemo>(argc, argv, "Vulkan Deferred MRT");
}