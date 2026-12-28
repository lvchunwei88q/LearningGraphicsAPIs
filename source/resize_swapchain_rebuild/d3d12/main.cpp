// D3D12 resize_swapchain_rebuild entry point.
// Shared scaffolding (command line, window, context, frame loop, timing, --screenshot/--self-test)
// lives in common/DemoRunner.h; this example's code lives next to this file:
//   ResizeSwapchainResources.h — root signature, depth_test PSO (shader reused, not copied), cube
//                                VB/IB, command list, and the size-dependent depth buffer + DSV
//                                (RebuildDepthTarget on resize)
//   ResizeSwapchainDemo.h      — per-frame cube recording, Resize(width,height) path, WM_SIZE
//                                handling hookup (via DemoRunner + Window), --resize-test script
#include "ResizeSwapchainDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ResizeSwapchainDemo>(argc, argv, "D3D12 Resize Swap Chain Rebuild");
}