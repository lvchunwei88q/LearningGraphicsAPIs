// D3D12 render_to_texture entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code is next to this file:
//   RenderToTextureResources.h — one-time setup (two root signatures/PSOs, offscreen RGBA8 target + D32 depth, RTV/DSV/SRV, cube buffers)
//   RenderToTextureDemo.h      — per-frame recording: pass 1 cube -> offscreen, pass 2 fullscreen triangle sampling it -> back buffer
#include "RenderToTextureDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::RenderToTextureDemo>(argc, argv, "D3D12 Render To Texture");
}