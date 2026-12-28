// D3D12 compute_shader entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   ComputeShaderResources.h — one-time setup (compute/present root signatures + PSOs, UAV texture with u0/t0 views)
//   ComputeShaderDemo.h      — per-frame recording: Dispatch(160,90,1) plasma -> barrier -> fullscreen present
#include "ComputeShaderDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ComputeShaderDemo>(argc, argv, "D3D12 Compute Shader");
}