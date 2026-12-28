// D3D12 blending_msaa entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code lives next to this file:
//   BlendingMsaaResources.h — one-time setup: root signature, 4x MSAA color/depth targets + TEXTURE2DMS
//                             views, cube/quad buffers, opaque + transparent PSOs (one shader pair)
//   BlendingMsaaDemo.h      — per-frame recording: opaque cube -> transparent quads far->near ->
//                             ResolveSubresource to the back buffer with explicit barriers
#include "BlendingMsaaDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::BlendingMsaaDemo>(argc, argv, "D3D12 Blending and MSAA");
}