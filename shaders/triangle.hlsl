// ---------------------------------------------------------------------------
// One HLSL source, two compile targets (CMake runs dxc twice at build time):
//
//   D3D12 : dxc -T vs_6_0 -E VSMain  triangle.hlsl -Fo triangle.vs.cso   (DXIL bytecode)
//   Vulkan: dxc -T vs_6_0 -E VSMain -spirv triangle.hlsl -Fo triangle.vs.spv (SPIR-V)
//
// Notes:
//   * Vertex positions are computed directly from SV_VertexID, so neither backend needs
//     a vertex buffer or an input layout (D3D12 InputLayout is empty, Vulkan VertexInput all zeros).
//   * dxc maps semantics such as SV_Position / COLOR0 to SPIR-V BuiltIn/Location automatically,
//     so the same source also runs on Vulkan without rewriting it as GLSL.
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position; // clip-space position
    float4 color    : COLOR0;      // vertex color, interpolated and passed to the PS
};

// Three vertices (NDC space, Y up)
static const float2 kPositions[3] = {
    float2( 0.0f,  0.7f),   // top
    float2( 0.7f, -0.6f),   // bottom right
    float2(-0.7f, -0.6f),   // bottom left
};

static const float3 kColors[3] = {
    float3(0.85f, 0.55f, 1.00f),  // light purple
    float3(0.35f, 0.85f, 1.00f),  // cyan blue
    float3(1.00f, 0.45f, 0.70f),  // pink
};

VSOutput VSMain(uint vertexID : SV_VertexID) {
    VSOutput output;
    output.position = float4(kPositions[vertexID], 0.0f, 1.0f);
    output.color = float4(kColors[vertexID], 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    return input.color;
}