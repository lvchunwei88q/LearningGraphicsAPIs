// Vulkan blending_msaa entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code lives next to this file:
//   BlendingMsaaResources.h — one-time setup: 4x MSAA color/depth targets, resolved image, offscreen render pass,
//                             cube/quad buffers, opaque + transparent MSAA pipelines (one shader pair) + present pipeline
//   BlendingMsaaDemo.h      — per-frame recording: opaque cube -> transparent quads far->near -> resolve -> present
#include <volk.h>

#include "VkContext.h"
#include "BlendingMsaaDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::BlendingMsaaDemo>(argc, argv, "Vulkan Blending and MSAA");
}