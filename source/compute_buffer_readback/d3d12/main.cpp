// D3D12 compute_buffer_readback entry point.
// Shared scaffolding (command line, window, context, frame loop, --screenshot/--self-test) lives in
// common/DemoRunner.h; this example's code is next to this file:
//   ComputeBufferReadbackResources.h — buffers (UPLOAD input / DEFAULT UAV output / READBACK result),
//                                      descriptor heap, root signatures, PSOs, one-shot compute + copy
//                                      + fence + Map + numeric verification against the CPU reference
//   ComputeBufferReadbackDemo.h      — runs the validation once on the first frame, then presents
//                                      the validated output buffer as 32x32 colour blocks.
#include "ComputeBufferReadbackDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ComputeBufferReadbackDemo>(
        argc, argv, "D3D12 Compute Buffer Readback");
}