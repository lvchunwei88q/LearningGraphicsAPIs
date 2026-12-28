// Vulkan compute_buffer_readback entry point.
// Shared scaffolding lives in common/DemoRunner.h; this example's code is next to this file:
//   ComputeReadbackResources.h — buffers, descriptor sets, pipelines, one-shot dispatch/copy/fence/map/verify
//   ComputeBufferReadbackDemo.h — one-shot validation on frame 1, then present 32x32 colour blocks
#include <volk.h>

#include "VkContext.h"
#include "ComputeBufferReadbackDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ComputeBufferReadbackDemo>(argc, argv, "Vulkan Compute Buffer Readback");
}