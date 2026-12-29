// ---------------------------------------------------------------------------
// cubemap_skybox.hlsl — shared by both D3D12 and Vulkan (DXIL + SPIR-V).
//
// OBJECT PASS: the rotating cube samples the environment cubemap with a reflection vector.
//   Vertex input : POSITION (float3, offset 0) + NORMAL (float3, offset 12) — 24-byte vertex
//   Constants b0 : TransformData { float4x4 mvp; float4x4 world; } = 128 bytes, VERTEX visibility
//                    D3D12 : root constants (32 DWORDs, SetGraphicsRoot32BitConstants)
//                    Vulkan: push constants (128 bytes, vkCmdPushConstants)
//   Texture t0   : TextureCube<float4> gEnv — 6 faces of 64x64 RGBA8, face order +X,-X,+Y,-Y,+Z,-Z
//                    D3D12 : SRV with D3D12_SRV_DIMENSION_TEXTURECUBE in a descriptor table
//                    Vulkan: VkImageView with VK_IMAGE_VIEW_TYPE_CUBE at set 0 binding 0
//   Sampler s0   : LINEAR min/mag/mip, CLAMP on U/V/W (cube edges clamp per-face)
//                    D3D12 : static sampler in the root signature
//                    Vulkan: VkSampler written at set 0 binding 1
//
// Matrix convention: as in every demo, the CPU uploads CommonMath's float4x4 unchanged and the
// shader multiplies row vectors (mul(v, M)); for a vector w = 0 the translation column cancels,
// so worldPos uses w = 1 and worldNormal uses w = 0.
//
// Camera position is a compile-time constant (same value in both backends): the camera is fixed
// at (2.6, 2.0, 3.4) for the whole demo, so the reflection vector is computed in world space:
//   V = normalize(cameraPos - worldPos), N = normalize(worldNormal), R = reflect(-V, N)
// This is the exact same V/N as the skybox view ray at the screen center, so the cube reflects
// the part of the cubemap that lies behind the camera.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // float3, offset 0
    float3 normal   : NORMAL;   // float3, offset 12
};

struct VSOutput {
    float4 position    : SV_Position;
    float3 worldPos    : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
};

struct TransformData {
    float4x4 mvp;
    float4x4 world;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<TransformData> Transform : register(b0);
[[vk::binding(0, 0)]] TextureCube<float4> gEnv : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
ConstantBuffer<TransformData> Transform : register(b0);
TextureCube<float4> gEnv : register(t0);
SamplerState gSampler : register(s0);
#endif

static const float3 kCameraPos = float3(2.6f, 2.0f, 3.4f);

VSOutput VSMain(VSInput input) {
    VSOutput output;
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.worldPos = mul(float4(input.position, 1.0f), Transform.world).xyz;
    output.worldNormal = mul(float4(input.normal, 0.0f), Transform.world).xyz;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float3 V = normalize(kCameraPos - input.worldPos); // fragment -> camera
    const float3 N = normalize(input.worldNormal);
    const float3 R = reflect(-V, N); // reflect the view vector about the surface normal
    const float4 env = gEnv.Sample(gSampler, R);
    return float4(env.rgb, 1.0f);
}