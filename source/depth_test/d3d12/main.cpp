// D3D12 depth_test entry point.
// All shared scaffolding (command line, window, context, frame loop, timing, exceptions) lives in
// common/DemoRunner.h; the example itself lives in DepthTestDemo.h next to this file.
#include "DepthTestDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::DepthTestDemo>(argc, argv, "D3D12 Depth Test");
}