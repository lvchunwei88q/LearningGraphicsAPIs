// ---------------------------------------------------------------------------
// render_to_texture_present.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// PASS 2 of the render_to_texture example: a fullscreen triangle that samples the offscreen color
// texture and writes it to the back buffer.
//
//   * No vertex buffer, no index buffer, no input layout: VSMain gets SV_VertexID in 0..2 and
//     computes both clip position and UV on the fly (D3D12 DrawInstanced(3, 1, 0, 0) <->
//     Vulkan vkCmdDraw(3, 1, 0, 0)).
//        id 0 -> uv (0, 0) -> clip (-1,  1)  top-left
//        id 1 -> uv (2, 0) -> clip ( 3,  1)  right edge, outside the viewport
//        id 2 -> uv (0, 2) -> clip (-1, -3)  bottom edge, outside the viewport
//     One triangle covers the whole viewport (no diagonal seam that a two-triangle quad can show),
//     and the UV range below the screen still clamps to the texture edge.
//     UV origin is top-left with v growing downward, matching the offscreen RGBA8 render target.
//   * Constants: NONE. Everything the pass needs is in its resource binding and the vertex id.
//   * Texture  : t0 gOffscreen — RGBA8_UNORM 1280x720, the pass-1 render target
//                    D3D12 : SRV in a shader-visible descriptor table (root parameter 0)
//                    Vulkan: descriptor set 0, binding 0 (SAMPLED_IMAGE)
//   * Sampler  : s0 gSampler — POINT filtering, CLAMP addressing on U and V
//                    D3D12 : static sampler baked into the root signature (no sampler heap)
//                    Vulkan: descriptor set 0, binding 1 (SAMPLER)
//     Why POINT + CLAMP: the offscreen texture and the back buffer are both 1280x720, so the
//     present pass is a 1:1 copy (each screen pixel maps to one texel center). Nearest filtering
//     reproduces the rendered texel exactly without blending neighbors, and CLAMP keeps the
//     off-screen triangle vertices' uv > 1 at the border instead of wrapping. (A scaled UI blit
//     would choose LINEAR instead.)
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
// Explicit descriptor set / binding for Vulkan (same layout as texture_sampling.hlsl):
// offscreen color at set 0 binding 0 (SAMPLED_IMAGE), sampler at set 0 binding 1 (SAMPLER).
[[vk::binding(0, 0)]] Texture2D<float4> gOffscreen : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
Texture2D<float4> gOffscreen : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // Vertex-id trick for a fullscreen triangle:
    //   id 0 -> (0, 0), id 1 -> (2, 0), id 2 -> (0, 2).
    // (C-style casts: dxc rejects C++ static_cast in HLSL.)
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));

    VSOutput output;
    output.uv = uv;
    // uv (0,0) is the top-left of the screen: clip (-1, +1); uv (1,1) is bottom-right: (+1, -1).
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float4 texel = gOffscreen.Sample(gSampler, input.uv);
    // Force alpha to 1 like texture_sampling.hlsl; blending is disabled in this PSO.
    return float4(texel.rgb, 1.0f);
}