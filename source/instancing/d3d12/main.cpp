// D3D12 instancing entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   InstancingResources.h — one-time creation (root signature, PSO, cube buffers, 125 generated instances)
//   InstancingDemo.h      — per-frame constants update and single DrawIndexedInstanced call
#include "InstancingDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::InstancingDemo>(argc, argv, "D3D12 Instancing");
}