// ---------------------------------------------------------------------------
// render_to_texture_scene.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// PASS 1 of the render_to_texture example: the ordinary rotating-cube scene, but it is drawn into
// an OFFSCREEN RGBA8 texture (plus its own D32_FLOAT depth buffer) instead of the back buffer.
//
// It deliberately reuses depth_test's ingredients:
//   * vertex input : POSITION (float3) + COLOR (float3) — stride 24, common::VertexPC,
//                    the same 8 corners / 36 uint16 indices as depth_test;
//   * constants b0 : Transform { float4x4 mvp } — 64 bytes, VERTEX stage;
//                    D3D12 root constants (16 DWORDs) <-> Vulkan push constants (64 bytes).
// The CPU builds mvp exactly like depth_test:
//   world = RotateY(time * 0.8) * RotateX(time * 0.48)
//   view  = LookAt({2.6, 2.0, 3.4}, {0, 0, 0}, {0, 1, 0})
//   proj  = Perspective(0.9 rad, 1280 / 720, 0.1, 100)
//   mvp   = proj * view * world
//
// Extra feature over depth_test: localPosition (the cube-space [-1, 1] corner) is passed to the
// pixel shader to add diagonal light bands across every face. That makes the offscreen image
// unmistakably "the scene we rendered" even on a face whose vertex colors happen to be similar,
// and it needs no extra constants or vertex attributes.
//
// Matrix convention (same as every other example): CPU uploads CommonMath's row-major matrix
// unchanged; HLSL's default column-major cbuffer reads it transposed, so mul(float4(pos, 1), mvp)
// equals the CPU's column-vector M * v.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // common::VertexPC, offset 0
    float3 color    : COLOR;    // common::VertexPC, offset 12
};

struct VSOutput {
    float4 position      : SV_Position;
    float3 color         : COLOR;
    float3 localPosition : TEXCOORD0; // cube-space corner in [-1, 1], drives the face bands
};

struct TransformData {
    float4x4 mvp;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<TransformData> Transform : register(b0);
#else
ConstantBuffer<TransformData> Transform : register(b0);
#endif

VSOutput VSMain(VSInput input) {
    VSOutput output;
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.color = input.color;
    output.localPosition = input.position;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // Diagonal bands in cube-local space: wave repeats across each face, frac() wraps it to 0..1,
    // and shade stays in [0.70, 1.0] so the corner colors remain clearly readable (and never vanish
    // against the black clear color). Pure arithmetic (no trig), so both backends match closely.
    const float wave = input.localPosition.x +
                       input.localPosition.y * 1.3f +
                       input.localPosition.z * 0.7f;
    const float bands = frac(wave * 1.5f + 0.5f);
    const float shade = 0.70f + 0.30f * bands;
    // Output alpha forced to 1: the offscreen RGBA8 target is opaque, and the present pass samples
    // only .rgb anyway.
    return float4(input.color * shade, 1.0f);
}