// ---------------------------------------------------------------------------
// deferred_mrt_lighting.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// PASS 2 of the deferred_mrt example: a fullscreen triangle (SV_VertexID, no vertex buffer)
// reads the G-buffer textures + depth as SRVs and writes the lit result to the back buffer.
//
// G-buffer SRV bindings (fixed contract for both backends):
//   t0 / set 0 binding 0 : gAlbedo   R8G8B8A8_UNORM      pass-1 SV_Target0
//   t1 / set 0 binding 1 : gNormal   R16G16B16A16_FLOAT  pass-1 SV_Target1 (n * 0.5 + 0.5)
//   t2 / set 0 binding 2 : gDepth    R32_FLOAT SRV view of the D32_FLOAT pass-1 depth
//   s0 / set 0 binding 3 : gSampler  POINT filtering, CLAMP addressing
// D3D12 binds s0 as a static sampler in the root signature; Vulkan uses a sampler object in the
// descriptor set. POINT + CLAMP gives a 1:1 texel lookup for the 1280x720 fullscreen pass.
//
// Output layout (fixed contract):
//   uv.x < 0.50  : directional lighting on the G-buffer normal + albedo
//   uv.x >= 0.50 : depth visualization (linearized depth mapped to a blue->warm ramp)
// The right half is the visible proof that depth really moved DEPTH_WRITE ->
// PIXEL_SHADER_RESOURCE and is sampled as an SRV; the left half shows the lighting
// reconstructed from the other two G-buffer attachments.
//
// Lighting constants (kept as literals so DXIL and SPIR-V fold the exact same numbers):
//   light direction  = normalized (0.6, 0.7, 0.4) = (0.597022, 0.696526, 0.398015)
//   ndl              = saturate(dot(normal, lightDir))
//   lit              = albedo * (0.20 + 0.80 * ndl)
// Depth linearization (right-handed, D3D depth range 0..1, near = 0.1, far = 100):
//   linearDepth = (near * far) / (far - rawDepth * (far - near))
//   depthT      = saturate(linearDepth / 8.0)
//   depthColor  = lerp(float3(0.05, 0.10, 0.22), float3(0.70, 0.62, 0.38), depthT)
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::binding(0, 0)]] Texture2D<float4> gAlbedo : register(t0);
[[vk::binding(1, 0)]] Texture2D<float4> gNormal : register(t1);
[[vk::binding(2, 0)]] Texture2D<float>  gDepth  : register(t2);
[[vk::binding(3, 0)]] SamplerState      gSampler : register(s0);
#else
Texture2D<float4> gAlbedo : register(t0);
Texture2D<float4> gNormal : register(t1);
Texture2D<float>  gDepth  : register(t2);
SamplerState      gSampler : register(s0);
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
    const float3 albedo = gAlbedo.SampleLevel(gSampler, input.uv, 0.0f).rgb;
    const float3 encodedNormal = gNormal.SampleLevel(gSampler, input.uv, 0.0f).rgb;
    const float rawDepth = gDepth.SampleLevel(gSampler, input.uv, 0.0f);

    // Decode the world-space normal stored as n * 0.5 + 0.5 in the FP16 G-buffer attachment.
    const float3 normal = encodedNormal * 2.0f - 1.0f;
    const float3 lightDir = float3(0.597022f, 0.696526f, 0.398015f);
    const float ndl = saturate(dot(normal, lightDir));
    const float3 litColor = albedo * (0.20f + 0.80f * ndl);

    // Right-handed D3D perspective depth (0 = near, 1 = far) -> linear distance from the camera.
    const float kNear = 0.1f;
    const float kFar = 100.0f;
    const float linearDepth = (kNear * kFar) / (kFar - rawDepth * (kFar - kNear));
    const float depthT = saturate(linearDepth / 8.0f);
    const float3 depthColor = lerp(float3(0.05f, 0.10f, 0.22f),
                                   float3(0.70f, 0.62f, 0.38f), depthT);

    const float3 finalColor = (input.uv.x < 0.50f) ? litColor : depthColor;
    return float4(finalColor, 1.0f);
}