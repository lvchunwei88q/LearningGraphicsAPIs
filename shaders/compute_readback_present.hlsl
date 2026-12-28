// ---------------------------------------------------------------------------
// compute_readback_present.hlsl — shared by D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// Presentation half of compute_buffer_readback. The compute pass runs and is verified once, then
// every frame this fullscreen triangle draws the 1024-element output buffer as a 32x32 grid of
// colour blocks. It is deliberately trivial: the point of the demo is the GPU -> CPU readback and
// numeric comparison, not the picture, but --screenshot / --self-test still need real pixels.
//
//   * No vertex buffer, no index buffer, no input layout: VSMain uses SV_VertexID (0..2) to build
//     one fullscreen triangle, exactly like render_to_texture_present.hlsl.
//   * Binding: t0 gOutput — a StructuredBuffer<float4> read-only view of the SAME output buffer
//     that the compute shader wrote through u0 (D3D12: a second SRV descriptor in the same
//     shader-visible CBV_SRV_UAV heap; Vulkan contract: set 0 binding 0 storage buffer read-only).
//   * No constants, no sampler: the grid is a fixed 32x32 cells and each cell maps to one element
//     index = cell.y * 32 + cell.x.
//   * Channel mapping for the display only: saturate(v.rgb * 0.08 + 0.45). The verification
//     compares the raw float4 values, never these display colours.
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::binding(0, 0)]] StructuredBuffer<float4> gOutput : register(t0);
#else
StructuredBuffer<float4> gOutput : register(t0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // Fullscreen triangle: id 0 -> uv(0,0), id 1 -> uv(2,0), id 2 -> uv(0,2).
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));
    VSOutput output;
    output.uv = uv;
    // uv (0,0) is top-left: clip (-1, +1); uv (1,1) is bottom-right: clip (+1, -1).
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // 32 x 32 cells = 1024 elements. min() clamps the bottom/right edge (and the off-screen
    // triangle vertices' uv > 1) to the last cell so the index never leaves [0, 1023].
    const uint2 cell = min((uint2)(input.uv * 32.0f), uint2(31u, 31u));
    const uint index = cell.y * 32u + cell.x;
    const float4 value = gOutput[index];

    // Display-only mapping from the computed values (roughly -4..9) into 0..1.
    const float3 color = saturate(value.rgb * 0.08f + 0.45f);
    return float4(color, 1.0f);
}