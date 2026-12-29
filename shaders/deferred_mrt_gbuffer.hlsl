// ---------------------------------------------------------------------------
// deferred_mrt_gbuffer.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// PASS 1 of the deferred_mrt example: the rotating cube from depth_test is drawn into a
// two-attachment G-buffer plus a D32_FLOAT depth buffer.
//
// MRT outputs (fixed contract for both backends):
//   SV_Target0 : R8G8B8A8_UNORM          albedo  = the depth_test per-vertex RGB color, alpha 1
//   SV_Target1 : R16G16B16A16_FLOAT      world-space normal encoded as normal * 0.5 + 0.5, alpha 1
//   DSV        : D32_FLOAT               depth, LESS test + depth write ALL
//
// The cube has the same 8 vertices / 36 uint16 indices as depth_test (position + color only), so
// there is no per-vertex normal attribute. The face normal is reconstructed exactly per fragment
// from the interpolated cube-local position: on any cube face the face axis is exactly +-1 while
// the other two components stay in (-1, 1), so the component with the largest absolute value
// identifies the face; its sign gives the outward direction. That local normal is then rotated
// into world space by Frame.world (a pure rotation; no scale, so no inverse-transpose needed).
//
// Constants b0 "Frame" (128 bytes, VERTEX + PIXEL stages):
//   float4x4 mvp;    world * view * projection, same camera/animation as depth_test
//   float4x4 world;  pure rotation, used only by PSMain to rotate the face normal
//   D3D12 : 32 root constants (SetGraphicsRoot32BitConstants, 32 DWORDs)
//   Vulkan: 128-byte push constant block (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
//
// Matrix convention (same as every other example): the CPU uploads CommonMath's row-major matrix
// unchanged; HLSL's default column-major cbuffer reads it transposed, so mul(rowVec, matrix)
// equals the CPU's column-vector matrix * vector. The same rule applies to the normal.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // common::VertexPC, offset 0
    float3 color    : COLOR;    // common::VertexPC, offset 12
};

struct VSOutput {
    float4 position      : SV_Position;
    float3 color         : COLOR;
    float3 localPosition : TEXCOORD0; // cube-space corner in [-1, 1], drives the face normal
};

struct FrameData {
    float4x4 mvp;
    float4x4 world;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<FrameData> Frame : register(b0);
#else
ConstantBuffer<FrameData> Frame : register(b0);
#endif

VSOutput VSMain(VSInput input) {
    VSOutput output;
    output.position = mul(float4(input.position, 1.0f), Frame.mvp);
    output.color = input.color;
    output.localPosition = input.position;
    return output;
}

struct PSOutput {
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
};

PSOutput PSMain(VSOutput input) {
    // Pick the cube face from the largest absolute local coordinate. All comparisons are plain
    // >= on interpolated values; the face axis is +-1 across the whole face, so this is stable
    // and identical on both backends.
    const float3 localAbs = abs(input.localPosition);
    float3 localNormal = float3(0.0f, 0.0f, 0.0f);
    if (localAbs.x >= localAbs.y && localAbs.x >= localAbs.z) {
        localNormal.x = (input.localPosition.x >= 0.0f) ? 1.0f : -1.0f;
    } else if (localAbs.y >= localAbs.z) {
        localNormal.y = (input.localPosition.y >= 0.0f) ? 1.0f : -1.0f;
    } else {
        localNormal.z = (input.localPosition.z >= 0.0f) ? 1.0f : -1.0f;
    }

    // Row-vector multiply: equals CPU world * localNormal (see matrix convention note above).
    const float3 worldNormal = mul(float4(localNormal, 0.0f), Frame.world).xyz;

    PSOutput output;
    output.albedo = float4(input.color, 1.0f);
    output.normal = float4(worldNormal * 0.5f + 0.5f, 1.0f);
    return output;
}