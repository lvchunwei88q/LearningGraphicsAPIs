// D3D12 resource binding entry point.
// All shared scaffolding (command line, window, context, frame loop, timing, exceptions) lives in
// common/DemoRunner.h; the example itself lives in ResourceBindingDemo.h + ShaderBinding.*.
#include "ResourceBindingDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ResourceBindingDemo>(argc, argv, "D3D12 Resource Binding");
}