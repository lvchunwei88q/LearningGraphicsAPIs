// D3D12 resource_states entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   ResourceStatesResources.h — one-time setup (3 root signatures, 3 PSOs, offscreen/copyTarget/depth textures, RTV/DSV/SRV/UAV heaps, cube buffers)
//   ResourceStatesDemo.h      — per-frame recording: scene -> display 1 -> copy -> compute UAV -> display 2, with explicit [STATE] barriers
#include "ResourceStatesDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ResourceStatesDemo>(argc, argv, "D3D12 Resource States");
}