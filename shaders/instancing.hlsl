// ---------------------------------------------------------------------------
// instancing.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// One DrawIndexedInstanced(36, 125) call draws 125 cubes (the same 8-vertex / 36-index cube
// used by depth_test): the vertex buffer holds only 8 corners, while a second, per-instance
// buffer holds one 80-byte InstanceData record per cube. The input assembler advances the
// per-instance attributes once per instance (InstanceDataStepRate = 1) while re-reading the
// same 8 vertices for every instance.
//
// Interface:
//   Per-vertex input (D3D12 input slot 0 / Vulkan binding 0, stride 12, common::VertexP):
//     POSITION  float3  offset 0
//   Per-instance input (D3D12 input slot 1 / Vulkan binding 1, stride 80, step rate 1,
//                       common::InstanceData):
//     INSTANCE0 float4  offset 0    \  four rows = the COLUMNS of the column-vector model
//     INSTANCE1 float4  offset 16    | matrix (the transposed CPU matrix, see the matrix note
//     INSTANCE2 float4  offset 32    | below). HLSL input layouts can carry at most 4 floats
//     INSTANCE3 float4  offset 48   /  per semantic, so a float4x4 has to be split over
//                                     four semantics INSTANCE0..3 (or TEXCOORD0..3).
//     COLOR     float4  offset 64   per-instance RGBA tint (rgb used, a = 1)
//   Constants b0 SceneData (128 bytes, VERTEX):
//     viewProj      float4x4  offset 0   fixed  P * V
//     fieldRotation float4x4  offset 64  updated once per frame: RotateY(time * 0.25)
//     D3D12 : root constants (SetGraphicsRoot32BitConstants, 32 DWORDs)
//     Vulkan: push constants (vkCmdPushConstants, 128 bytes, offset 0)
//
// Why float4x4 as four float4 semantics instead of, say, a rotation quaternion or position/
// scale triple? A general 4x4 model matrix is the most direct way to show how per-instance
// data enters a shader, and 4x4 + 4 floats (80 bytes) is still tiny for 125 instances
// (10,000 bytes total). Splitting it into 4 semantics is a fixed constraint of the input
// layouts (a single element is at most a float4), not a stylistic choice.
//
// Matrix convention (same as depth_test.hlsl / texture_sampling.hlsl):
//   Every matrix is uploaded as raw row-major floats. The cbuffer uses HLSL's default
//   column-major layout, so reading viewProj / fieldRotation gives the transpose and the
//   row-vector multiply mul(rowVec, M) equals the CPU's column-vector M * v.
//   For the per-instance attributes there is no cbuffer layout step: CPU stores the model
//   matrix TRANSPOSED in the 4 INSTANCE rows (each row is one column of the CPU matrix).
//   `float4x4(i0, i1, i2, i3)` therefore builds the same transposed form, and
//   mul(float4(position, 1), model) again equals the CPU's model * position.
//   Net result: world = fieldRotation * (model * position), clip = viewProj * world.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position  : POSITION;  // per-vertex, 8 cube corners in [-1, 1]
    float4 instance0 : INSTANCE0; // model matrix column 0 (= row 0 of the transposed matrix)
    float4 instance1 : INSTANCE1; // model matrix column 1
    float4 instance2 : INSTANCE2; // model matrix column 2
    float4 instance3 : INSTANCE3; // model matrix column 3 (translation in xyz, w = 1)
    float4 color     : COLOR;     // per-instance tint
};

struct VSOutput {
    float4 position : SV_Position;
    float3 color    : COLOR;
};

struct SceneData {
    float4x4 viewProj;      // offset 0,  64 bytes: P * V, computed once at startup
    float4x4 fieldRotation; // offset 64, 64 bytes: RotateY(time * kSpinSpeed), one matrix per frame
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<SceneData> Scene : register(b0);
#else
ConstantBuffer<SceneData> Scene : register(b0);
#endif

VSOutput VSMain(VSInput input) {
    // Rebuild the transposed model matrix row by row; see the matrix convention note above.
    const float4x4 model = float4x4(input.instance0, input.instance1, input.instance2,
                                    input.instance3);
    float4 worldPosition = mul(float4(input.position, 1.0f), model);

    // One shared rotation matrix spins the entire 5x5x5 field around the world Y axis. The
    // CPU only computes this single matrix per frame; the 125 per-instance matrices were
    // built once at startup and are never touched again.
    worldPosition = mul(worldPosition, Scene.fieldRotation);

    VSOutput output;
    output.position = mul(worldPosition, Scene.viewProj);

    // No normal attribute (the vertex is position-only): a cheap position-derived shade is
    // enough to tell the three visible faces of each cube apart and keep the field readable.
    // Local position components are -1/+1, so this ranges from 0.55 (bottom-left) to 1.0
    // (top-right) without any lighting constant or extra vertex data.
    const float shade = 0.55f + 0.25f * (input.position.y * 0.5f + 0.5f) +
                        0.20f * (input.position.x * 0.5f + 0.5f);
    output.color = input.color.rgb * shade;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // Flat opaque per-instance color, no texture and no lighting model.
    return float4(input.color, 1.0f);
}