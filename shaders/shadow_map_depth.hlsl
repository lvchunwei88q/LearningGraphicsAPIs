// ---------------------------------------------------------------------------
// shadow_map_depth.hlsl — SHADOW PASS (depth only), shared by D3D12 and Vulkan.
//
// PASS 1 of the shadow_map example renders the scene FROM THE LIGHT:
//   * there is no color target at all; the only output is depth, stored in a
//     1024x1024 D32_FLOAT shadow map cleared to 1.0 (far);
//   * VSMain projects the object-space vertex into light clip space with
//     lightViewProj * world (both from the b0 constants block below);
//   * depth test LESS + depth write ON keeps the fragment nearest to the light
//     per texel — that stored depth is what the main pass compares against;
//   * PSMain is never bound to the PSO: it only exists because the project's
//     add_shader_set() compiles a vs/ps pair from every HLSL file (D3D12 uses a
//     VS-only PSO with PS = null, Vulkan a vertex-stage-only pipeline).
//
// Constants (identical in shadow_map.hlsl):
//   b0 "ShadowConstants" = 192 bytes = 3 float4x4 matrices
//     viewProj      : camera view * projection       (unused here, used by the main VS)
//     lightViewProj : light view * orthographic      (used here)
//     world         : per-object model matrix        (used here)
//   D3D12 : root constants, SetGraphicsRoot32BitConstants(0, 48, &constants, 0)
//   Vulkan: push constant block, 192 bytes, VK_SHADER_STAGE_VERTEX_BIT
//
// Matrix convention: same as every demo in this project (CommonMath.h): the CPU
// stores float4x4 row-major and uploads the bytes unchanged; HLSL's default
// column-major layout reads them transposed, so the row-vector multiply
// mul(float4(pos, 1), M) equals the CPU's column-vector M * pos.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // ShadowVertex.position (offset 0)
    float3 color    : COLOR;    // unused here; kept so the shadow and main PSOs share one input layout
    float3 normal   : NORMAL;   // unused here
};

struct ShadowConstants {
    float4x4 viewProj;
    float4x4 lightViewProj;
    float4x4 world;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<ShadowConstants> Constants : register(b0);
#else
ConstantBuffer<ShadowConstants> Constants : register(b0);
#endif

float4 VSMain(VSInput input) : SV_Position {
    // light clip = lightViewProj * world * position (row-vector form: mul(v, M)).
    const float4 worldPos = mul(float4(input.position, 1.0f), Constants.world);
    return mul(worldPos, Constants.lightViewProj);
}

float4 PSMain() : SV_Target {
    // Never bound (the shadow PSO has no pixel shader). Dummy return so dxc can compile the ps profile.
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}
