// Vulkan gpu_timing entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   GpuTimingResources.h - depth_test cube scene + VkQueryPool(QUERY_TYPE_TIMESTAMP) / timestampPeriod
//   GpuTimingDemo.h      - per-frame recording, WaitIdle + vkGetQueryPoolResults, prints
//                          "[TIMING] frame=<N> ms=<value>" once per rendered frame
#include "GpuTimingDemo.h"

#include "DemoRunner.h"
#include "VkContext.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::GpuTimingDemo>(argc, argv, "Vulkan GPU Timing");
}