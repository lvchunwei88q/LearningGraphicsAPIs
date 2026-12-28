// ---------------------------------------------------------------------------
// compute_readback.hlsl — shared by D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// The compute half of compute_buffer_readback: read 1024 float4 elements from a StructuredBuffer,
// apply one exact, easy-to-check operation per element, and write the result to an
// RWStructuredBuffer that the CPU will copy back to a readback heap and verify element by element.
//
//   out = in * 2.0 + float4(1, 2, 3, 4)
//
// Why this operation:
//   * input values are exact binary fractions (multiples of 1/4, 1/2, 1 and 1/8), so multiply by
//     2 and add small integers are exact in float32 — no rounding, no denormal, no FMA ambiguity.
//     The CPU reference in common/DemoAssets.h (ComputeReadbackExpected) is expected to match
//     bit-for-bit, so the validation can use tolerance 0 and still be a fair test.
//   * there is no time input and no randomness: the verification result is reproducible.
//
// Thread mapping (the reason for numthreads(64,1,1)):
//   * each thread processes ELEMENTS_PER_THREAD = 8 consecutive elements, so the thread count is
//     1024 / 8 = 128 threads. With 64 threads per group (two 32-wide warps / AMD wavefronts on
//     every common GPU), Dispatch(2, 1, 1) covers all 1024 elements with no bounds tail on the
//     default size; the index < elementCount guard still protects other sizes.
//   * 64x1x1 is deliberately simple for the first readback example: one linear DispatchThreadID.x
//     maps directly to element ranges, making the input/output indexing easy to audit. An 8x8x1
//     mapping would also work but adds a 2D index calculation without teaching anything extra here.
//
// D3D12 bindings:
//   b0 : root constants (16 bytes: elementCount, elementsPerThread, breakLastElement, padding)
//        bound with SetComputeRoot32BitConstants(0, 4, &params, 0)
//   t0 : input  StructuredBuffer<float4>   — SRV in a shader-visible CBV_SRV_UAV heap (root param 1)
//   u0 : output RWStructuredBuffer<float4> — UAV in the same heap (root param 2)
//
// Vulkan bindings (same layout when compiled with -DSPIRV_PUSH_CONSTANTS=1):
//   b0 : push constant block (16 bytes, VK_SHADER_STAGE_COMPUTE_BIT)
//   set 0 binding 0 : input storage buffer (read-only)
//   set 0 binding 1 : output storage buffer (read-write)
//   The CPU must dispatch ceil(1024 / (64 * 8)) = 2 groups of 64x1x1.
//
// Fault injection for the negative control (--expect-failure):
//   When breakLastElement != 0, the LAST element skips the final +1 on X (out.x = in.x * 2.0 + 0.0
//   instead of +1.0). Nothing else changes. The demo's readback self-test must notice this single
//   value difference (element 1023, channel 0, delta -1.0) and exit non-zero, proving the check is
//   reading real GPU results instead of always printing PASS.
// ---------------------------------------------------------------------------

struct ReadbackParams {
    uint elementCount;        // number of float4 elements in the input/output buffers (1024)
    uint elementsPerThread;   // elements processed by one invocation (8)
    uint breakLastElement;    // 0 = correct shader, 1 = deliberate last-element X fault (negative control)
    uint padding;             // keep the block 16 bytes (4 DWORDs) for root constants / push constants
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]] ConstantBuffer<ReadbackParams> Params : register(b0);
[[vk::binding(0, 0)]] StructuredBuffer<float4> gInput : register(t0);
[[vk::binding(1, 0)]] RWStructuredBuffer<float4> gOutput : register(u0);
#else
ConstantBuffer<ReadbackParams> Params : register(b0);
StructuredBuffer<float4> gInput : register(t0);
RWStructuredBuffer<float4> gOutput : register(u0);
#endif

// 64 threads per group = two 32-thread vector groups on every common GPU; see the thread-mapping
// comment above for why 64x1x1 (linear index) and why each thread handles 8 elements.
[numthreads(64, 1, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint threadIndex = dispatchThreadId.x;
    const uint baseIndex = threadIndex * Params.elementsPerThread;

    for (uint i = 0u; i < Params.elementsPerThread; ++i) {
        const uint index = baseIndex + i;
        // Guard only matters for non-default sizes; for 1024 elements / 8 per thread the dispatch
        // has 128 threads and exactly covers [0, 1024), so no active thread is masked off.
        if (index >= Params.elementCount) {
            break;
        }

        const float4 inputValue = gInput[index];
        // Exact arithmetic on the generated lattice: multiply by 2 and add a small integer.
        float4 outputValue = inputValue * 2.0f + float4(1.0f, 2.0f, 3.0f, 4.0f);

        // Negative control (--expect-failure): drop the final +1 on X for the very last element.
        // Equivalent to out.x = in.x * 2.0 + 0.0 — a single, unambiguous mismatch at element 1023.
        if (Params.breakLastElement != 0u && index + 1u == Params.elementCount) {
            outputValue.x -= 1.0f;
        }

        gOutput[index] = outputValue;
    }
}