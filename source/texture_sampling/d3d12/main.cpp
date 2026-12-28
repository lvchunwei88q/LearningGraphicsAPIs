// D3D12 texture_sampling entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   TextureSamplingResources.h — one-time creation (root signature, PSO, buffers, texture upload, SRV)
//   TextureSamplingDemo.h      — per-frame MVP update and command recording
#include "TextureSamplingDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::TextureSamplingDemo>(argc, argv, "D3D12 Texture Sampling");
}