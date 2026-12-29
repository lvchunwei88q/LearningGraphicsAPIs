// ---------------------------------------------------------------------------
// cubemap_skybox_sky.hlsl — shared by both D3D12 and Vulkan (DXIL + SPIR-V).
//
// SKYBOX PASS: a fullscreen triangle with no vertex buffer; the pixel shader samples the
// environment cubemap with the camera view ray of each screen pixel.
//   Vertex input : NONE (SV_VertexID in 0..2 builds the triangle)
//   Constants b0 : SkyData { float4 right; float4 up; float4 forward; float4 pad; } = 64 bytes,
//                  VERTEX visibility (D3D12 root constants 16 DWORDs / Vulkan push constants)
//                    right   = cameraRight * tan(fovY/2) * aspect
//                    up      = cameraTrueUp * tan(fovY/2)
//                    forward = cameraForward (normalized)
//                  so for NDC (x, y): ray = forward + right * x + up * y.
//   Texture t0   : TextureCube<float4> gEnv  (same cubemap as the object pass)
//   Sampler s0   : LINEAR, CLAMP on U/V/W
//
// Fullscreen triangle layout is the same SV_VertexID trick as render_to_texture_present.hlsl:
//   id 0 -> uv (0,0) -> NDC (-1, +1) top-left
//   id 1 -> uv (2,0) -> NDC (+3, +1) right edge outside the viewport
//   id 2 -> uv (0,2) -> NDC (-1, -3) bottom edge outside the viewport
// The pipeline is drawn first with depth test/write disabled; the object pass then draws the
// cube on top with the normal D32 depth test.
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float3 rayDir   : TEXCOORD0;
};

struct SkyData {
    float4 right;   // xyz = cameraRight * tan(fovY/2) * aspect
    float4 up;      // xyz = cameraTrueUp * tan(fovY/2)
    float4 forward; // xyz = cameraForward
    float4 pad;     // keeps the block 64 bytes (16 DWORDs) on both APIs
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<SkyData> Sky : register(b0);
[[vk::binding(0, 0)]] TextureCube<float4> gEnv : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
ConstantBuffer<SkyData> Sky : register(b0);
TextureCube<float4> gEnv : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // (0,0), (2,0), (0,2) — C-style casts because dxc rejects C++ casts in HLSL.
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));
    // uv (0,0) is the top-left of the screen: clip (-1, +1); uv (1,1) is bottom-right: (+1, -1).
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

    VSOutput output;
    output.position = float4(ndc, 1.0f, 1.0f); // z = 1.0 (far plane); depth test is OFF for the sky
    output.rayDir = Sky.forward.xyz + Sky.right.xyz * ndc.x + Sky.up.xyz * ndc.y;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float3 dir = normalize(input.rayDir);
    const float4 env = gEnv.Sample(gSampler, dir);
    return float4(env.rgb, 1.0f);
}