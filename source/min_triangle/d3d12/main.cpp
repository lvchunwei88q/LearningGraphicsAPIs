// D3D12 minimal triangle entry point.
// All shared scaffolding (command line, window, context, frame loop, timing, exceptions) lives in
// common/DemoRunner.h; the example itself lives in TriangleDemo.h next to this file.
#include "TriangleDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::TriangleDemo>(argc, argv, "D3D12 Minimal Triangle");
}