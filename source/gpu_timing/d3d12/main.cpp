// D3D12 gpu_timing entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   GpuTimingResources.h — depth_test cube scene + D3D12 timestamp query heap / readback buffer
//   GpuTimingDemo.h      — per-frame recording, WaitForGpu + readback, prints
//                          "[TIMING] frame=<N> ms=<value>" once per rendered frame
#include "GpuTimingDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::GpuTimingDemo>(argc, argv, "D3D12 GPU Timing");
}