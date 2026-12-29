// D3D12 shadow_map entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   ShadowMapResources.h — one-time creation (root signature, 1024x1024 D32 shadow map, scene
//                          depth buffer, scene geometry, shadow PSO + main PSO)
//   ShadowMapDemo.h      — per-frame recording: shadow pass from the light, then the main pass
//                          that samples the shadow map with 3x3 PCF
#include "ShadowMapDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ShadowMapDemo>(argc, argv, "D3D12 Shadow Map");
}