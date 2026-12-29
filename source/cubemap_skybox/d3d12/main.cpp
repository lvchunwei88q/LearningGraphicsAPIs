// D3D12 cubemap_skybox entry point.
// Shared scaffolding (window, context, frame loop, --screenshot/--self-test/--freeze-time) lives in
// common/DemoRunner.h; this example's code is next to this file:
//   CubemapSkyboxResources.h - cube map upload + TEXTURECUBE SRV, sky/object PSOs
//   CubemapSkyboxDemo.h      - per-frame recording: sky fullscreen pass + reflective cube pass
#include "CubemapSkyboxDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::CubemapSkyboxDemo>(argc, argv, "D3D12 Cubemap Skybox");
}