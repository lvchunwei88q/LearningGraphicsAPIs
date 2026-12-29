// Vulkan shadow map entry point.
// All shared scaffolding (command line, window, context, frame loop, timing, exceptions) lives in
// common/DemoRunner.h; the example itself lives in ShadowMapDemo.h next to this file.
#include <volk.h>

#include "VkContext.h"
#include "ShadowMapDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ShadowMapDemo>(argc, argv, "Vulkan Shadow Map");
}