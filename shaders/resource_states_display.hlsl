// ---------------------------------------------------------------------------
// resource_states_display.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// PASS 2 (and the final display after the compute pass) of the resource_states example: a
// fullscreen SV_VertexID triangle samples the offscreen RGBA8_UNORM texture as an SRV and
// outputs a simple per-channel inversion to the back buffer.
//
// Bindings (fixed contract for both backends):
//   t0 / set 0 binding 0 : gSource  R8G8B8A8_UNORM texture (pass-1 render target, later SRV)
//   s0 / set 0 binding 1 : gSampler POINT filtering, CLAMP addressing
// D3D12 bakes s0 into the root signature as a static sampler; Vulkan uses a sampler object in
// the descriptor set. The fullscreen pass is 1:1 (1280x720 -> 1280x720) with no constants.
//
// Processing: out.rgb = 1 - texel.rgb (alpha forced to 1). This makes the difference between
// the first display (before the copy/UAV/compute cycle) and the final display (after the
// compute shader tinted the offscreen texture in place) obvious in the captured frame.
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::binding(0, 0)]] Texture2D<float4> gSource : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
Texture2D<float4> gSource : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // Fullscreen triangle from the vertex id (same trick as render_to_texture_present.hlsl):
    // id 0 -> uv (0,0), id 1 -> uv (2,0), id 2 -> uv (0,2); uv origin is top-left.
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));
    VSOutput output;
    output.uv = uv;
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float3 texel = gSource.SampleLevel(gSampler, input.uv, 0.0f).rgb;
    return float4(1.0f - texel, 1.0f);
}