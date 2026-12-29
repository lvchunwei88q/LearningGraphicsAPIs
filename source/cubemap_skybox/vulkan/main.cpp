// Vulkan cubemap_skybox entry point.
// Shared scaffolding (window, context, frame loop, --screenshot/--self-test/--freeze-time) lives in
// common/DemoRunner.h; the whole example is in CubemapSkyboxDemo.h next to this file.
#include "CubemapSkyboxDemo.h"

#include "DemoRunner.h"
#include "VkContext.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::CubemapSkyboxDemo>(argc, argv, "Vulkan Cubemap Skybox");
}