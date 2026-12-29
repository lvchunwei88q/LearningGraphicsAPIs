// ---------------------------------------------------------------------------
// shadow_map.hlsl — MAIN PASS, shared by D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// Draws the lit scene and the shadows cast by the shadow pass (shaders/shadow_map_depth.hlsl):
//
//   VSMain:
//     worldPos    = world * position                 (object -> world)
//     SV_Position = viewProj * worldPos              (camera clip position)
//     lightClip   = lightViewProj * worldPos         (orthographic light clip; w == 1)
//     worldNormal = world * normal                   (world matrices here are rigid: rotation + translation)
//   PSMain:
//   * shadowCoord: lightClip.xyz are already NDC (orthographic: w == 1)
//       uv       = ( lightClip.x * 0.5 + 0.5,  0.5 - lightClip.y * 0.5 )   NDC y up -> texel v down
//       refDepth = lightClip.z - (kShadowBias + kShadowSlopeBias * tan(theta)), tan(theta) from N.L
//     PCF: 3x3 fixed taps around uv; each tap is SampleCmpLevelZero(s0, tapUv, refDepth)
//          -> 1.0 when refDepth <= storedDepth (lit), 0.0 when occluded.
//          The 9 results are summed in a fixed order and divided by 9.
//     Light: Lambert N.L with kLightDir, ambient survives in shadow:
//          color = baseColor * (kAmbient + (1 - kAmbient) * saturate(N.L) * shadow)
//
// Constants (same 192-byte block as shadow_map_depth.hlsl):
//   b0 { float4x4 viewProj; float4x4 lightViewProj; float4x4 world; }
//   D3D12 : root constants (48 DWORDs)
//   Vulkan: push constant block (192 bytes, VK_SHADER_STAGE_VERTEX_BIT)
//
// Resources (main pass only):
//   t0 gShadowMap     : 1024x1024 D32_FLOAT shadow map
//                       D3D12 : SRV (R32_FLOAT view) in a shader-visible descriptor table (root parameter 1)
//                       Vulkan: descriptor set 0, binding 0 (SAMPLED_IMAGE)
//   s0 gShadowSampler : COMPARISON sampler, LESS_EQUAL, POINT (unfiltered), CLAMP on U/V/W
//                       D3D12 : static sampler baked into the root signature
//                       Vulkan: VkSampler compareEnable = VK_TRUE, compareOp = LESS_OR_EQUAL,
//                               filter NEAREST, addressMode CLAMP_TO_EDGE on set 0, binding 1
//   Comparison direction (must be identical on both APIs):
//     "refDepth compareOp storedDepth" -> returns 1.0 when the fragment is at least as close
//     to the light as the nearest occluder stored in the shadow map.
//
// Cross-backend determinism (values are written down here on purpose — do not let the driver choose):
//   * kShadowBias / kShadowSlopeBias : depth bias subtracted from the fragment's light depth
//                     (constant part + slope-scaled part, see the constants below). The shadow pass
//                     does NOT use rasterizer DepthBias: D3D12 and Vulkan scale it differently for
//                     D32_FLOAT, which would break the pixel-for-pixel match.
//   * kShadowTexel  : 1 / 1024, the 3x3 tap step in UV space.
//   * kLightDir     : normalized direction TO the light, mirrors the CPU light rig
//                     (eye (-4, 7, 2.5), target (0, 0.5, 0)): normalize(eye - target).
//   * kAmbient      : ambient fraction kept in shadowed regions.
//   * PCF tap order : dy = -1..1 outer, dx = -1..1 inner, sum / 9.
//   * Address mode  : CLAMP_TO_EDGE + shadow map cleared to 1.0, so taps outside the map read 1.0
//                     and compare as lit (no manual border test needed).
// ---------------------------------------------------------------------------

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

struct VSInput {
    float3 position : POSITION; // ShadowVertex.position, offset 0
    float3 color    : COLOR;    // ShadowVertex.color,    offset 12
    float3 normal   : NORMAL;   // ShadowVertex.normal,   offset 24
};

struct VSOutput {
    float4 position    : SV_Position;
    float3 color       : COLOR;
    float3 worldNormal : NORMAL;
    float4 lightClip   : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
// Explicit set/binding for Vulkan (same layout as texture_sampling.hlsl / render_to_texture_present.hlsl):
// shadow map at set 0 binding 0 (SAMPLED_IMAGE), comparison sampler at set 0 binding 1 (SAMPLER).
[[vk::binding(0, 0)]] Texture2D<float> gShadowMap : register(t0);
[[vk::binding(1, 0)]] SamplerComparisonState gShadowSampler : register(s0);
#else
Texture2D<float> gShadowMap : register(t0);
SamplerComparisonState gShadowSampler : register(s0);
#endif

// normalize(eye - target) = normalize((-4, 7, 2.5) - (0, 0.5, 0)) = normalize(-4, 6.5, 2.5)
static const float3 kLightDir = float3(-0.498059f, 0.809345f, 0.311286f);
// Depth bias = constant part + slope-scaled part (both in light NDC depth units [0, 1]).
// The orthographic light range is (far - near) = 20 - 1 = 19 world units and one shadow texel
// covers 12 / 1024 = 0.01172 world units, so a slanted surface moves (tan(theta) * 0.01172 / 19)
// depth per texel step. kShadowSlopeBias * tan(theta) covers that for grazing faces (the pillar
// sides, N.L ~ 0.31, tan ~ 3.05 -> ~0.003), kShadowBias is the constant floor for the ground
// (N.L ~ 0.81 -> total ~0.0015, about 2.4 texels of peter-panning instead of a huge constant).
static const float kShadowBias = 0.0008f;
static const float kShadowSlopeBias = 0.0010f;
static const float kShadowTexel = 1.0f / 1024.0f;
static const float kAmbient = 0.22f;

VSOutput VSMain(VSInput input) {
    VSOutput output;
    const float4 worldPos = mul(float4(input.position, 1.0f), Constants.world);
    output.position = mul(worldPos, Constants.viewProj);
    output.lightClip = mul(worldPos, Constants.lightViewProj);
    // Direction (not point): the translation part of the 3x3 cast does not affect normals.
    output.worldNormal = normalize(mul(input.normal, (float3x3)Constants.world));
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // Orthographic light projection: lightClip.w == 1, so xyz are already NDC:
    //   x, y in [-1, 1] (y up, the project's shared clip convention), z in [0, 1] (near..far).
    // Map to a shadow map lookup: u right (0..1), v DOWN (v = 0 is the row that NDC y = +1 wrote to).
    const float2 uv = float2(input.lightClip.x * 0.5f + 0.5f, 0.5f - input.lightClip.y * 0.5f);

    // Directional light diffuse term first: it also drives the slope-scaled bias below.
    const float3 N = normalize(input.worldNormal);
    const float ndotl = saturate(dot(N, kLightDir));
    // Slope-scaled bias: tan(theta) = sin/cos = sqrt(1 - (N.L)^2) / (N.L). Clamped so a face
    // pointing 90 degrees away from the light (ndotl -> 0, its diffuse term is already 0 anyway)
    // cannot produce an unbounded bias. Pure float math, identical on every backend.
    const float slope = sqrt(saturate(1.0f - ndotl * ndotl)) / max(ndotl, 0.05f);
    const float refDepth = input.lightClip.z - (kShadowBias + kShadowSlopeBias * slope);

    // 3x3 PCF. Tap offsets and summation order are fixed so both backends sum the same 9 values.
    float lit = 0.0f;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            const float2 tapUv = uv + float2((float)dx, (float)dy) * kShadowTexel;
            lit += gShadowMap.SampleCmpLevelZero(gShadowSampler, tapUv, refDepth);
        }
    }
    const float shadow = lit / 9.0f; // 1 = fully lit, 0 = fully in shadow

    // Directional light: diffuse term scaled by the PCF visibility, ambient kept everywhere.
    const float3 color = input.color * (kAmbient + (1.0f - kAmbient) * ndotl * shadow);
    return float4(color, 1.0f);
}
