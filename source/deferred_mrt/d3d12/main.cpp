// D3D12 deferred_mrt entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   DeferredMrtResources.h — one-time setup (two root signatures/PSOs, albedo + normal + depth G-buffer, RTV/DSV/SRV heaps, cube buffers)
//   DeferredMrtDemo.h      — per-frame recording: pass 1 cube -> G-buffer MRTs + depth, pass 2 fullscreen lighting/depth visualization -> back buffer
#include "DeferredMrtDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::DeferredMrtDemo>(argc, argv, "D3D12 Deferred MRT");
}