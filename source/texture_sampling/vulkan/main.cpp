// Vulkan texture sampling entry point.
// All shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; the example itself lives in TextureSamplingDemo.h next to this file.
#include <volk.h>

#include "VkContext.h"
#include "TextureSamplingDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::TextureSamplingDemo>(argc, argv, "Vulkan Texture Sampling");
}