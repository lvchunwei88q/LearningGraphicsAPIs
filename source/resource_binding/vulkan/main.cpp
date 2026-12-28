// Vulkan resource binding entry point.
// All shared scaffolding (command line, window, context, frame loop, timing, exceptions) lives in
// common/DemoRunner.h; the example itself lives in ResourceBindingDemo.h + ShaderBinding.*.
#include <volk.h>

#include "VkContext.h"
#include "ResourceBindingDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ResourceBindingDemo>(argc, argv, "Vulkan Resource Binding");
}