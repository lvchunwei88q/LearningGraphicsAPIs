// ---------------------------------------------------------------------------
// [Shadow Map] D3D12 resources — creation and one-time setup
//
// Split from ShadowMapDemo.h (same pattern as RenderToTextureResources.h): this file owns
// everything created once in Init() and the static scene description both backends share;
// ShadowMapDemo.h records the two passes of every frame.
//
// What this example adds over the previous demos:
//   1. A DEPTH-ONLY pass rendered from the light's point of view into an offscreen depth
//      texture (the shadow map): 1024x1024 D32_FLOAT, cleared to 1.0, LESS depth test,
//      depth writes on, no color target. The light is a directional light modeled as an
//      orthographic camera: lightViewProj = Orthographic(...) * LookAt(lightEye, target, up).
//   2. The SAME depth texture read back in the main pass as t0 through a COMPARISON sampler:
//      the pixel shader compares its own light-space depth against the depth stored in the map
//      (SampleCmpLevelZero) with a fixed 3x3 PCF kernel and darkens the occluded fragments.
//
// Resource timeline of the shadow map (one texture, two views, two roles):
//   created                : DEPTH_WRITE  (on the GPU, DSV of the shadow pass)
//   shadow pass (pass 1)   : written as depth via the DSV (cleared to 1.0 first)
//   barrier                : DEPTH_WRITE -> PIXEL_SHADER_RESOURCE
//   main pass (pass 2)     : read as t0 through the R32_FLOAT SRV + comparison sampler
//   barrier                : PIXEL_SHADER_RESOURCE -> DEPTH_WRITE  (ready for next frame)
//   Two barriers per frame. Omitting either one is a resource-state bug the debug layer
//   reports; D3D12 would also still use the old state for the view.
//
// D3D12 <-> Vulkan mapping for the new concepts:
//   D32_FLOAT shadow texture (DEFAULT heap) + DSV + R32_FLOAT SRV
//                                       <-> VkImage (VK_FORMAT_D32_FLOAT, DEPTH_ATTACHMENT |
//                                           SAMPLED usage) + depth VkImageView + sampled VkImageView
//   VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL <-> DEPTH_WRITE
//   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL         <-> PIXEL_SHADER_RESOURCE
//   depth-only PSO (VS only, NumRenderTargets = 0, DSVFormat = D32_FLOAT)
//                                       <-> graphics pipeline with only a vertex stage and
//                                           VkPipelineDepthStencilStateCreateInfo (test LESS, write on)
//   static comparison sampler s0        <-> VkSampler compareEnable = VK_TRUE,
//                                           compareOp = VK_COMPARE_OP_LESS_OR_EQUAL, NEAREST, CLAMP_TO_EDGE
//   b0 root constants (48 DWORDs = 192 bytes = 3 float4x4)
//                                       <-> push constant block 192 bytes, VK_SHADER_STAGE_VERTEX_BIT
//
// Cross-backend pixel parity contract (the Vulkan twin must reproduce every item):
//   * Scene geometry: the SAME ShadowVertex { position, color, normal } (36 bytes) stream built
//     by BuildShadowScene() below — copy that function and the constants next to it verbatim.
//   * Light rig: kLightEye / kLightTarget / kLightUp / kLightOrthoHalfExtent / kLightNear /
//     kLightFar below; shaders/shadow_map.hlsl mirrors the resulting direction as kLightDir.
//   * Camera: LookAt({4.5, 4.5, 6.5}, {0.0, 0.8, 0.0}, {0, 1, 0}), Perspective(0.9, aspect, 0.1, 100).
//   * Per-object world matrices: see ShadowMapDemo.h RenderFrame (ground identity, rotating cube
//     Translate(0,1,0) * RotateY(time * 0.8), pillar Translate(-2.4,1.5,0.4), box Translate(2.4,0.6,-1.4)).
//   * Draw list: ground, cube, pillar, box — 4 indexed draws per pass, in that order.
//   * Shadow pass: 1024x1024 D32_FLOAT cleared to 1.0, LESS + write on, cull BACK, front CCW,
//     NO rasterizer depth bias (the bias lives in the main pass pixel shader as a constant).
//   * Shadow map clear + clamp sampler + kShadowBias in the shared HLSL are what keep the
//     comparison away from the driver default behaviors.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"

namespace demo {

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// Scene vertex format (local to this demo so common/Vertex.h stays untouched):
//   position : float3  offset 0    -> HLSL POSITION
//   color    : float3  offset 12   -> HLSL COLOR
//   normal   : float3  offset 24   -> HLSL NORMAL
// 36 bytes, tightly packed. Vulkan twin: attributes at locations 0/1/2,
// VK_FORMAT_R32G32B32_SFLOAT, binding stride 36.
// ---------------------------------------------------------------------------
struct ShadowVertex {
    float position[3];
    float color[3];
    float normal[3];
};
static_assert(sizeof(ShadowVertex) == 36, "ShadowVertex must stay tightly packed at 36 bytes");

// ---------------------------------------------------------------------------
// Light rig (CPU side). Keep the numbers in sync with kLightDir in shaders/shadow_map.hlsl:
//   direction TO the light = normalize(eye - target) = normalize(-4, 6.5, 2.5)
//                          = (-0.498059, 0.809345, 0.311286)
// The orthographic half extent 6 covers the whole 8x8 ground as seen from the light
// (measured light-view extents of the scene: x ~ [-5.51, 5.51], y ~ [-4.75, 4.17]).
// ---------------------------------------------------------------------------
inline constexpr float kLightEye[3] = {-4.0f, 7.0f, 2.5f};
inline constexpr float kLightTarget[3] = {0.0f, 0.5f, 0.0f};
inline constexpr float kLightUp[3] = {0.0f, 1.0f, 0.0f};
inline constexpr float kLightOrthoHalfExtent = 6.0f;
inline constexpr float kLightNear = 1.0f;
inline constexpr float kLightFar = 20.0f;
inline constexpr UINT kShadowMapSize = 1024;

// Translation matrix in the project's row-major / column-vector convention (v' = M * v):
// the offset sits in the last column, exactly what TransformPoint() in CommonMath.h uses.
inline common::float4x4 Translation(float x, float y, float z) {
    common::float4x4 r = common::Identity();
    r.m[0][3] = x;
    r.m[1][3] = y;
    r.m[2][3] = z;
    return r;
}

// Right-handed orthographic projection with a [0, 1] depth range (D3D12 and Vulkan clip space):
//   x' = 2x/(r-l) - (r+l)/(r-l)
//   y' = 2y/(t-b) - (t+b)/(t-b)
//   z' = (-z_view - n) / (f - n)      (the view looks down -Z, so visible z_view is in [-f, -n])
// This is the D3D "OffCenterRH" orthographic form; D32_FLOAT depth keeps it exact enough for both APIs.
inline common::float4x4 Orthographic(float left, float right, float bottom, float top,
                                     float nearZ, float farZ) {
    common::float4x4 r{};
    r.m[0][0] = 2.0f / (right - left);
    r.m[0][3] = -(right + left) / (right - left);
    r.m[1][1] = 2.0f / (top - bottom);
    r.m[1][3] = -(top + bottom) / (top - bottom);
    r.m[2][2] = -1.0f / (farZ - nearZ);
    r.m[2][3] = -nearZ / (farZ - nearZ);
    r.m[3][3] = 1.0f;
    return r;
}

// The one light matrix both passes and both backends must agree on:
//   lightViewProj = Orthographic(left, right, bottom, top, near, far) * LookAt(eye, target, up)
// Same Multiply() order as every camera matrix in this project: the rightmost applies first.
inline common::float4x4 LightViewProjection() {
    const common::float4x4 view = common::LookAt({kLightEye[0], kLightEye[1], kLightEye[2]},
                                                 {kLightTarget[0], kLightTarget[1], kLightTarget[2]},
                                                 {kLightUp[0], kLightUp[1], kLightUp[2]});
    const common::float4x4 projection =
        Orthographic(-kLightOrthoHalfExtent, kLightOrthoHalfExtent,
                     -kLightOrthoHalfExtent, kLightOrthoHalfExtent, kLightNear, kLightFar);
    return common::Multiply(projection, view);
}

// ---------------------------------------------------------------------------
// Static scene description shared by both backends (pure data, no graphics API types).
// Copy this block verbatim into the Vulkan twin so both sides upload identical buffers.
//
// Four objects, drawn in this order in both passes:
//   0 ground        : y = 0 quad, x/z in [-4, 4], normal (0, 1, 0), CCW seen from above
//   1 rotating cube : unit cube (half extent 1) centered at the origin, faces colored differently,
//                     spun around Y and lifted to y = 1 (sits on the ground) by its world matrix
//   2 pillar        : tall static box, half extents (0.55, 1.5, 0.55) at (-2.4, 1.5, 0.4)
//   3 low box       : static box, half extents (0.8, 0.6, 0.8) at (2.4, 0.6, -1.4)
// ---------------------------------------------------------------------------
struct ShadowObjectRange {
    std::uint32_t firstIndex = 0; // offset into ShadowSceneData::indices
    std::uint32_t indexCount = 0;
};

struct ShadowSceneData {
    std::vector<ShadowVertex> vertices;
    std::vector<std::uint16_t> indices;
    ShadowObjectRange objects[4];
};

// Appends one flat quad: 4 vertices (same normal and color on all four) + 2 triangles.
// corners[] must be listed counter-clockwise as seen from OUTSIDE (cross(b-a, c-a) = outward normal).
inline void AppendQuadFace(std::vector<ShadowVertex>& vertices, std::vector<std::uint16_t>& indices,
                           const float corners[4][3], const float normal[3], const float color[3]) {
    const std::uint16_t base = static_cast<std::uint16_t>(vertices.size());
    for (int i = 0; i < 4; ++i) {
        ShadowVertex vertex{};
        std::memcpy(vertex.position, corners[i], sizeof(vertex.position));
        std::memcpy(vertex.color, color, sizeof(vertex.color));
        std::memcpy(vertex.normal, normal, sizeof(vertex.normal));
        vertices.push_back(vertex);
    }
    const std::uint16_t tri[6] = {
        base, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(base + 2),
        base, static_cast<std::uint16_t>(base + 2), static_cast<std::uint16_t>(base + 3),
    };
    indices.insert(indices.end(), tri, tri + 6);
}

// Appends a closed axis-aligned box centered at the origin with half extents (hx, hy, hz):
// 6 faces x 4 vertices = 24 vertices (each face owns its corners so normal/color are flat
// per face), 36 indices. Every face is CCW seen from outside — the same winding depth_test uses.
// faceColor[6] gives one RGB color per face in the order +X, -X, +Y, -Y, +Z, -Z.
inline void AppendBox(std::vector<ShadowVertex>& vertices, std::vector<std::uint16_t>& indices,
                      float hx, float hy, float hz, const float faceColor[6][3]) {
    const float px[4][3] = {{hx, -hy, hz}, {hx, -hy, -hz}, {hx, hy, -hz}, {hx, hy, hz}};
    const float nx[4][3] = {{-hx, -hy, -hz}, {-hx, -hy, hz}, {-hx, hy, hz}, {-hx, hy, -hz}};
    const float py[4][3] = {{-hx, hy, hz}, {hx, hy, hz}, {hx, hy, -hz}, {-hx, hy, -hz}};
    const float ny[4][3] = {{-hx, -hy, -hz}, {hx, -hy, -hz}, {hx, -hy, hz}, {-hx, -hy, hz}};
    const float pz[4][3] = {{-hx, -hy, hz}, {hx, -hy, hz}, {hx, hy, hz}, {-hx, hy, hz}};
    const float nz[4][3] = {{hx, -hy, -hz}, {-hx, -hy, -hz}, {-hx, hy, -hz}, {hx, hy, -hz}};
    const float nPX[3] = {1.0f, 0.0f, 0.0f};
    const float nNX[3] = {-1.0f, 0.0f, 0.0f};
    const float nPY[3] = {0.0f, 1.0f, 0.0f};
    const float nNY[3] = {0.0f, -1.0f, 0.0f};
    const float nPZ[3] = {0.0f, 0.0f, 1.0f};
    const float nNZ[3] = {0.0f, 0.0f, -1.0f};

    AppendQuadFace(vertices, indices, px, nPX, faceColor[0]);
    AppendQuadFace(vertices, indices, nx, nNX, faceColor[1]);
    AppendQuadFace(vertices, indices, py, nPY, faceColor[2]);
    AppendQuadFace(vertices, indices, ny, nNY, faceColor[3]);
    AppendQuadFace(vertices, indices, pz, nPZ, faceColor[4]);
    AppendQuadFace(vertices, indices, nz, nNZ, faceColor[5]);
}

inline ShadowSceneData BuildShadowScene() {
    ShadowSceneData scene;

    // 0. Ground: single y = 0 quad, x/z in [-4, 4], light neutral gray.
    const float groundColor[3] = {0.52f, 0.52f, 0.55f};
    const float groundNormal[3] = {0.0f, 1.0f, 0.0f};
    const float groundCorners[4][3] = {
        {-4.0f, 0.0f, 4.0f}, {4.0f, 0.0f, 4.0f}, {4.0f, 0.0f, -4.0f}, {-4.0f, 0.0f, -4.0f}};
    scene.objects[0].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendQuadFace(scene.vertices, scene.indices, groundCorners, groundNormal, groundColor);
    scene.objects[0].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[0].firstIndex;

    // 1. Rotating cube: unit cube centered on the origin; one color per face (+X, -X, +Y, -Y, +Z, -Z).
    const float cubeColors[6][3] = {
        {0.85f, 0.35f, 0.30f}, // +X red
        {0.35f, 0.75f, 0.40f}, // -X green
        {0.85f, 0.78f, 0.38f}, // +Y yellow
        {0.45f, 0.45f, 0.50f}, // -Y gray (never seen)
        {0.35f, 0.55f, 0.85f}, // +Z blue
        {0.72f, 0.45f, 0.78f}, // -Z purple
    };
    scene.objects[1].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendBox(scene.vertices, scene.indices, 1.0f, 1.0f, 1.0f, cubeColors);
    scene.objects[1].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[1].firstIndex;

    // 2. Pillar: orange tall box (1.1 x 3.0 x 1.1 world units).
    const float pillarColor[3] = {0.82f, 0.56f, 0.30f};
    const float pillarColors[6][3] = {{pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0] * 1.1f, pillarColor[1] * 1.1f, pillarColor[2] * 1.1f},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]}};
    scene.objects[2].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendBox(scene.vertices, scene.indices, 0.55f, 1.5f, 0.55f, pillarColors);
    scene.objects[2].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[2].firstIndex;

    // 3. Low box: teal box (1.6 x 1.2 x 1.6 world units).
    const float boxColor[3] = {0.32f, 0.66f, 0.68f};
    const float boxColors[6][3] = {{boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0] * 1.1f, boxColor[1] * 1.1f, boxColor[2] * 1.1f},
                                   {boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0], boxColor[1], boxColor[2]}};
    scene.objects[3].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendBox(scene.vertices, scene.indices, 0.8f, 0.6f, 0.8f, boxColors);
    scene.objects[3].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[3].firstIndex;

    return scene;
}

class ShadowMapResources {
public:
    static constexpr DXGI_FORMAT kShadowMapFormat = DXGI_FORMAT_D32_FLOAT; // same depth format as depth_test
    static constexpr DXGI_FORMAT kSceneDepthFormat = DXGI_FORMAT_D32_FLOAT;

    // Root-constant block, 192 bytes, must match ShadowConstants in BOTH shared HLSL files:
    //   struct ShadowConstants { float4x4 viewProj; float4x4 lightViewProj; float4x4 world; };
    // D3D12 root constants <-> Vulkan push constants (both inline the bytes in the command stream).
    struct ShadowConstants {
        common::float4x4 viewProj;      // camera view * projection (main pass VS)
        common::float4x4 lightViewProj; // light view * orthographic (shadow pass VS + main pass VS)
        common::float4x4 world;         // per-object model matrix (both VS)
    };
    static_assert(sizeof(ShadowConstants) == 192, "ShadowConstants must stay 192 bytes (48 DWORDs)");

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateShadowMap();
        CreateSceneDepthBuffer();
        CreateSceneGeometry();
        CreatePipelineStates();
        CreateCommandList();
    }

    // Resets the demo command list for this frame slot. A reset command list forgets root
    // signature, PSO, descriptor heaps and IA state, so ShadowMapDemo.h binds them per pass.
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_mainPipelineState.Reset();
        m_shadowPipelineState.Reset();
        m_rootSignature.Reset();
        m_srvHeap.Reset();
        m_shadowDsvHeap.Reset();
        m_shadowMap.Reset();
        m_sceneDsvHeap.Reset();
        m_sceneDepthBuffer.Reset();
        m_indexBuffer.Reset();
        m_vertexBuffer.Reset();
        m_shadowVsBytecode.clear();
        m_mainVsBytecode.clear();
        m_mainPsBytecode.clear();
        m_scene = ShadowSceneData{};
        m_context = nullptr;
    }

    // --- shared by both passes ---
    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    const ShadowSceneData& Scene() const { return m_scene; }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

    // --- shadow pass (pass 1: depth from the light) ---
    ID3D12PipelineState* ShadowPipelineState() const { return m_shadowPipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE ShadowDsvHandle() const {
        return m_shadowDsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    ID3D12Resource* ShadowMap() const { return m_shadowMap.Get(); }

    // --- main pass (pass 2: camera view, samples the shadow map) ---
    ID3D12PipelineState* MainPipelineState() const { return m_mainPipelineState.Get(); }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE ShadowSrvTableHandle() const {
        return m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE SceneDsvHandle() const {
        return m_sceneDsvHeap->GetCPUDescriptorHandleForHeapStart();
    }

private:
    // Input layout for ShadowVertex, local to this demo (common/Vertex.h is not touched):
    // POSITION (offset 0) + COLOR (offset 12) + NORMAL (offset 24), all R32G32B32_FLOAT, slot 0.
    // The shadow PSO uses the same full layout even though its VS only reads POSITION — one
    // layout for both PSOs keeps the two pipelines interchangeable.
    static D3D12_INPUT_LAYOUT_DESC InputLayout() {
        static const D3D12_INPUT_ELEMENT_DESC elements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
             static_cast<UINT>(offsetof(ShadowVertex, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
             static_cast<UINT>(offsetof(ShadowVertex, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
             static_cast<UINT>(offsetof(ShadowVertex, normal)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        return D3D12_INPUT_LAYOUT_DESC{elements,
                                       static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
    }

    // UPLOAD-heap buffer: CPU writes it, GPU reads it directly. Fine for this static, few-KB
    // geometry (no staging copy needed).
    void CreateUploadBuffer(std::uint64_t size, ID3D12Resource** outResource) {
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        HR(m_context->Device()->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(outResource)));
    }

    // Writes the fixed D3D12 blend state shared by both PSOs: opaque, no blending. D3D12 requires
    // every field to hold a valid enum value even when blending is off (debug layer checks).
    static void FillOpaqueBlendState(D3D12_BLEND_DESC& blend) {
        blend.AlphaToCoverageEnable = FALSE;
        blend.IndependentBlendEnable = FALSE;
        D3D12_RENDER_TARGET_BLEND_DESC& rt = blend.RenderTarget[0];
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    // Writes the rasterizer state shared by both PSOs: solid fill, back-face culling, CCW = front
    // (the project's convention since depth_test), no rasterizer depth bias anywhere.
    static void FillRasterizerState(D3D12_RASTERIZER_DESC& raster) {
        raster.FillMode = D3D12_FILL_MODE_SOLID;
        raster.CullMode = D3D12_CULL_MODE_BACK;
        raster.FrontCounterClockwise = TRUE;
        raster.DepthBias = 0;
        raster.DepthBiasClamp = 0.0f;
        raster.SlopeScaledDepthBias = 0.0f;
        raster.DepthClipEnable = TRUE;
        raster.MultisampleEnable = FALSE;
        raster.AntialiasedLineEnable = FALSE;
        raster.ForcedSampleCount = 0;
        raster.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    }

    // Writes the depth-stencil state shared by both PSOs: depth test LESS + depth writes ON,
    // stencil off. In the shadow pass this keeps the nearest-to-light fragment; in the main pass
    // it is the ordinary camera depth test of depth_test.
    static void FillDepthStencilState(D3D12_DEPTH_STENCIL_DESC& depth) {
        depth.DepthEnable = TRUE;
        depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        depth.StencilEnable = FALSE;
        depth.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        depth.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        D3D12_DEPTH_STENCILOP_DESC keepOp{};
        keepOp.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        depth.FrontFace = keepOp;
        depth.BackFace = keepOp;
    }

    // =======================================================================
    // 1. Root signature (shared by both PSOs):
    //      b0 : 48 root 32-bit constants = 192 bytes = ShadowConstants (3 float4x4)
    //           Visible to ALL stages (the VS of both passes reads it; the PS reads none).
    //      param 1 : descriptor table with one SRV range at t0 = gShadowMap (PIXEL only)
    //      s0 : STATIC comparison sampler (LESS_EQUAL, POINT, CLAMP) baked into the root
    //           signature — D3D12 needs no sampler heap / bind call for it. The main pass PS
    //           only binds the t0 table; the shadow pass binds neither.
    // =======================================================================
    void CreateRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0; // register(t0) gShadowMap in shaders/shadow_map.hlsl
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0; // register(b0) ShadowConstants
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 48; // 192 bytes / 4
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; // only the main PS samples t0

        // Static comparison sampler (s0): the shadow map is sampled with SampleCmpLevelZero, so the
        // filter MUST be one of the COMPARISON filters (POINT here: 0/1 per tap, the 3x3 kernel in
        // the shader does the smoothing), the comparison is LESS_EQUAL ("refDepth <= storedDepth"
        // passes = lit), and CLAMP keeps out-of-map taps at the 1.0 clear value (lit).
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0; // register(s0) gShadowSampler
        sampler.RegisterSpace = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 2;
        desc.pParameters = params;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. Shadow map: 1024x1024 D32_FLOAT texture created in DEPTH_WRITE with clear value 1.0.
    //    One texture, two views:
    //      * DSV (CPU-only heap)              -> the shadow pass writes depth through it
    //      * SRV (SHADER_VISIBLE heap, R32_FLOAT) -> the main pass reads it as t0
    //    The resource must NOT be created with D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE (it is
    //    not), otherwise the SRV would be invalid. A depth resource is typeless to a view, and
    //    DXGI has no "D32_FLOAT" SRV format: the SRV format is DXGI_FORMAT_R32_FLOAT.
    //    Heap flags: the DSV heap is non-shader-visible, the SRV heap is SHADER_VISIBLE.
    // =======================================================================
    void CreateShadowMap() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT; // shadow depth stays in GPU-local memory

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kShadowMapSize;
        desc.Height = kShadowMapSize;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = kShadowMapFormat;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kShadowMapFormat;
        clearValue.DepthStencil = {1.0f, 0}; // 1.0 = farthest from the light

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clearValue, IID_PPV_ARGS(&m_shadowMap)));

        // DSV: written by the shadow pass.
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_shadowDsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kShadowMapFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_shadowMap.Get(), &dsvDesc,
                                       m_shadowDsvHeap->GetCPUDescriptorHandleForHeapStart());

        // SRV: sampled by the main pass (t0). Must be in a SHADER_VISIBLE heap.
        D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
        srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeapDesc.NumDescriptors = 1;
        srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)));

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R32_FLOAT; // typeless depth resource -> R32_FLOAT SRV
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_shadowMap.Get(), &srvDesc,
                                         m_srvHeap->GetCPUDescriptorHandleForHeapStart());

        LOG_INFO("[ShadowMap] %ux%u D32_FLOAT shadow map created (DSV for the shadow pass + R32_FLOAT SRV for the main pass)",
                 kShadowMapSize, kShadowMapSize);
    }

    // =======================================================================
    // 3. Scene depth buffer for the main pass (camera view) + DSV — the same setup as depth_test:
    //    D32_FLOAT at window size, created in DEPTH_WRITE, only ever used as a DSV, so it never
    //    needs a barrier.
    // =======================================================================
    void CreateSceneDepthBuffer() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = m_context->Width();
        depthDesc.Height = m_context->Height();
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kSceneDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kSceneDepthFormat;
        clearValue.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clearValue, IID_PPV_ARGS(&m_sceneDepthBuffer)));

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        heapDesc.NumDescriptors = 1;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_sceneDsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kSceneDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_sceneDepthBuffer.Get(), &dsvDesc,
                                       m_sceneDsvHeap->GetCPUDescriptorHandleForHeapStart());
    }

    // =======================================================================
    // 4. Scene geometry: BuildShadowScene() produces all 4 objects in one vertex/index buffer pair
    //    (76 vertices x 36 bytes, 114 uint16 indices), uploaded once in Init. Each draw call uses
    //    its own index range from ShadowSceneData::objects (firstIndex / indexCount).
    // =======================================================================
    void CreateSceneGeometry() {
        m_scene = BuildShadowScene();

        const UINT vbSize = static_cast<UINT>(m_scene.vertices.size() * sizeof(ShadowVertex));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, m_scene.vertices.data(), vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(ShadowVertex); // 36 bytes

        const UINT ibSize = static_cast<UINT>(m_scene.indices.size() * sizeof(std::uint16_t));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, m_scene.indices.data(), ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT; // one index = 2 bytes

        LOG_INFO("[ShadowMap] scene uploaded: %zu vertices (%zu bytes), %zu indices, 4 draw objects (ground, cube, pillar, box)",
                 m_scene.vertices.size(), sizeof(ShadowVertex), m_scene.indices.size());
    }

    // =======================================================================
    // 5. Two PSOs:
    //      shadow : VS only (PS = null), NumRenderTargets = 0, DSVFormat = D32_FLOAT
    //               -> renders DEPTH into the shadow map, no color output at all
    //      main   : VS + PS, RTVFormats[0] = back-buffer format, DSVFormat = D32_FLOAT
    //               -> ordinary camera pass that samples the shadow map in the PS
    //    Both share the root signature, input layout, rasterizer (BACK/CCW) and depth state
    //    (LESS + write ALL). The shadow pass deliberately uses depth bias 0 in the rasterizer:
    //    the acne offset is the shader-side kShadowBias in shadow_map.hlsl, identical on both backends.
    // =======================================================================
    void CreatePipelineStates() {
        m_shadowVsBytecode = common::LoadBinaryFile(SHADER_DIR "/shadow_map_depth.vs.cso");
        m_mainVsBytecode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.vs.cso");
        m_mainPsBytecode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.ps.cso");

        // --- shadow pass PSO: depth only, no pixel shader ---
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_shadowVsBytecode.data(), m_shadowVsBytecode.size()};
            desc.PS = {nullptr, 0}; // depth-only pass: no PS bound (PSMain of the shader is never used)
            desc.InputLayout = InputLayout();
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            FillRasterizerState(desc.RasterizerState);
            FillOpaqueBlendState(desc.BlendState);
            FillDepthStencilState(desc.DepthStencilState);
            desc.NodeMask = 0;
            desc.SampleMask = UINT_MAX;
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 0; // no color target; RTVFormats stays all UNKNOWN
            desc.DSVFormat = kShadowMapFormat;
            desc.pRootSignature = m_rootSignature.Get();
            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_shadowPipelineState)));
            LOG_INFO("Shadow PSO created (depth-only, VS %zu bytes, DSVFormat D32_FLOAT)",
                     m_shadowVsBytecode.size());
        }

        // --- main pass PSO: VS + PS, draws into the back buffer with the scene depth buffer ---
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_mainVsBytecode.data(), m_mainVsBytecode.size()};
            desc.PS = {m_mainPsBytecode.data(), m_mainPsBytecode.size()};
            desc.InputLayout = InputLayout();
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            FillRasterizerState(desc.RasterizerState);
            FillOpaqueBlendState(desc.BlendState);
            FillDepthStencilState(desc.DepthStencilState);
            desc.NodeMask = 0;
            desc.SampleMask = UINT_MAX;
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
            desc.DSVFormat = kSceneDepthFormat;
            desc.pRootSignature = m_rootSignature.Get();
            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_mainPipelineState)));
            LOG_INFO("Main PSO created (VS %zu bytes, PS %zu bytes, comparison sampler s0 LESS_EQUAL/POINT/CLAMP)",
                     m_mainVsBytecode.size(), m_mainPsBytecode.size());
        }
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_shadowPipelineState;
    ComPtr<ID3D12PipelineState> m_mainPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_shadowMap;
    ComPtr<ID3D12DescriptorHeap> m_shadowDsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;

    ComPtr<ID3D12Resource> m_sceneDepthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_sceneDsvHeap;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};
    ShadowSceneData m_scene;

    std::vector<std::uint8_t> m_shadowVsBytecode;
    std::vector<std::uint8_t> m_mainVsBytecode;
    std::vector<std::uint8_t> m_mainPsBytecode;
};

} // namespace demo