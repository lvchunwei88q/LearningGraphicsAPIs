// ---------------------------------------------------------------------------
// [Shadow Map] Vulkan resources — creation and one-time setup
//
// Split from ShadowMapDemo.h (same pattern as RenderToTextureResources.h): this file owns
// everything created once in Init() and the static scene description both backends share;
// ShadowMapDemo.h records the two passes of every frame.
//
// What this example adds over the previous demos:
//   1. A DEPTH-ONLY pass rendered from the light's point of view into an offscreen depth
//      texture (the shadow map): 1024x1024 D32_SFLOAT, cleared to 1.0, LESS depth test,
//      depth writes on, no color target. The light is a directional light modeled as an
//      orthographic camera: lightViewProj = Orthographic(...) * LookAt(lightEye, target, up).
//   2. The SAME depth texture read back in the main pass as a sampled image through a
//      COMPARISON sampler: the pixel shader compares its own light-space depth against the
//      depth stored in the map (SampleCmpLevelZero) with a fixed 3x3 PCF kernel.
//
// D3D12 <-> Vulkan mapping for the new concepts:
//   D32_FLOAT shadow texture (DEFAULT heap) + DSV + R32_FLOAT SRV
//                                       <-> VkImage (VK_FORMAT_D32_SFLOAT, DEPTH_STENCIL_ATTACHMENT |
//                                           SAMPLED usage) + depth attachment VkImageView + sampled
//                                           VkImageView (same image, two views)
//   D3D12_RESOURCE_STATE_DEPTH_WRITE               <-> VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE     <-> VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
//   depth-only PSO (VS only, NumRenderTargets=0)   <-> graphics pipeline with only a vertex stage
//                                                      and no color attachments
//   static comparison sampler s0 (LESS_EQUAL, POINT, CLAMP)
//                                       <-> VkSampler compareEnable = VK_TRUE,
//                                           compareOp = VK_COMPARE_OP_LESS_OR_EQUAL,
//                                           NEAREST filtering, CLAMP_TO_EDGE on U/V/W
//   b0 root constants (48 DWORDs = 192 bytes)      <-> push constant block 192 bytes,
//                                                      VK_SHADER_STAGE_VERTEX_BIT
//   one root signature for both PSOs               <-> one VkPipelineLayout (set 0 + push constants)
//                                                      used by both pipelines; the shadow pipeline
//                                                      simply never binds set 0
//
// Resource timeline of the shadow map (one image, two views, two roles):
//   created                    : VK_IMAGE_LAYOUT_UNDEFINED
//   before frame 1 pass 1      : UNDEFINED -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL (one-shot barrier)
//   shadow pass (pass 1)       : written as depth via the attachment view (cleared to 1.0 first),
//                                ends in DEPTH_STENCIL_ATTACHMENT_OPTIMAL (finalLayout)
//   barrier                    : DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   main pass (pass 2)         : read as set 0 binding 0 (SAMPLED_IMAGE) through the comparison
//                                sampler at set 0 binding 1
//   before next frame's pass 1 : SHADER_READ_ONLY_OPTIMAL -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//   So after the first frame there are TWO shadow-map barriers per frame, exactly like D3D12's
//   DEPTH_WRITE -> PIXEL_SHADER_RESOURCE -> DEPTH_WRITE pair.
//
// Cross-backend pixel parity contract (same items as source/shadow_map/d3d12/ShadowMapResources.h):
//   * Scene geometry: the SAME ShadowVertex { position, color, normal } (36 bytes) stream built
//     by BuildShadowScene() below — copied verbatim from the D3D12 twin.
//   * Light rig: kLightEye / kLightTarget / kLightUp / kLightOrthoHalfExtent / kLightNear /
//     kLightFar below; shaders/shadow_map.hlsl mirrors the resulting direction as kLightDir.
//   * Camera: LookAt({4.5, 4.5, 6.5}, {0.0, 0.8, 0.0}, {0, 1, 0}), Perspective(0.9, aspect, 0.1, 100).
//   * Per-object world matrices: see ShadowMapDemo.h RenderFrame (ground identity, rotating cube
//     Translate(0,1,0) * RotateY(time * 0.8), pillar Translate(-2.4,1.5,0.4), box Translate(2.4,0.6,-1.4)).
//   * Draw list: ground, cube, pillar, box — 4 indexed draws per pass, in that order.
//   * Shadow pass: 1024x1024 D32_SFLOAT cleared to 1.0, LESS + write on, cull BACK, front CCW,
//     NO rasterizer depth bias (the bias lives in the main pass pixel shader as a constant).
//   * Viewport: negative-height on BOTH passes (the project's Vulkan Y flip). In the shadow pass it
//     makes light NDC y = +1 land in texel row 0 = texture v = 0, which is what the shared
//     pixel shader's uv = (x * 0.5 + 0.5, 0.5 - y * 0.5) expects.
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "CommonMath.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "VkContext.h"
#include "Vertex.h"

namespace demo {

// ---------------------------------------------------------------------------
// Scene vertex format (local to this demo so common/Vertex.h stays untouched):
//   position : float3  offset 0    -> HLSL POSITION, Vk location 0
//   color    : float3  offset 12   -> HLSL COLOR,    Vk location 1
//   normal   : float3  offset 24   -> HLSL NORMAL,   Vk location 2
// 36 bytes, tightly packed. D3D12 twin: ShadowMapResources.h ShadowVertex.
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
// The orthographic half extent 6 covers the whole 8x8 ground as seen from the light.
// ---------------------------------------------------------------------------
inline constexpr float kLightEye[3] = {-4.0f, 7.0f, 2.5f};
inline constexpr float kLightTarget[3] = {0.0f, 0.5f, 0.0f};
inline constexpr float kLightUp[3] = {0.0f, 1.0f, 0.0f};
inline constexpr float kLightOrthoHalfExtent = 6.0f;
inline constexpr float kLightNear = 1.0f;
inline constexpr float kLightFar = 20.0f;
inline constexpr uint32_t kShadowMapSize = 1024;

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
// Copied verbatim from the D3D12 twin (frozen contract; CommonMath.h has no Orthographic()).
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
// Copied verbatim from the D3D12 twin so both sides upload identical buffers.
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
// per face), 36 indices. Every face is CCW seen from outside. faceColor[6] gives one RGB color
// per face in the order +X, -X, +Y, -Y, +Z, -Z.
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
    static constexpr VkFormat kShadowMapFormat = VK_FORMAT_D32_SFLOAT; // D3D12: DXGI_FORMAT_D32_FLOAT
    static constexpr VkFormat kSceneDepthFormat = VK_FORMAT_D32_SFLOAT;

    // Push-constant block, 192 bytes, must match ShadowConstants in BOTH shared HLSL files:
    //   struct ShadowConstants { float4x4 viewProj; float4x4 lightViewProj; float4x4 world; };
    // D3D12 root constants <-> Vulkan push constants (both inline the bytes in the command stream).
    struct ShadowConstants {
        common::float4x4 viewProj;      // camera view * projection (main pass VS)
        common::float4x4 lightViewProj; // light view * orthographic (shadow pass VS + main pass VS)
        common::float4x4 world;         // per-object model matrix (both VS)
    };
    static_assert(sizeof(ShadowConstants) == 192, "ShadowConstants must stay 192 bytes (48 DWORDs)");

    void Init(vk::Context& context) {
        m_context = &context;
        CreateShadowMap();
        CreateShadowRenderPassAndFramebuffer();
        CreateMainRenderPassAndFramebuffers();
        CreateSceneGeometry();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    void Shutdown() {
        VkDevice device = m_context ? m_context->Device() : VK_NULL_HANDLE;
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation.
        if (m_mainPipeline) vkDestroyPipeline(device, m_mainPipeline, nullptr);
        if (m_shadowPipeline) vkDestroyPipeline(device, m_shadowPipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // also frees m_descriptorSet
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        for (VkFramebuffer framebuffer : m_mainFramebuffers) {
            if (framebuffer) vkDestroyFramebuffer(device, framebuffer, nullptr);
        }
        for (VkImageView view : m_colorViews) {
            if (view) vkDestroyImageView(device, view, nullptr);
        }
        if (m_sceneDepthView) vkDestroyImageView(device, m_sceneDepthView, nullptr);
        if (m_sceneDepthImage) vkDestroyImage(device, m_sceneDepthImage, nullptr);
        if (m_sceneDepthMemory) vkFreeMemory(device, m_sceneDepthMemory, nullptr);
        if (m_mainRenderPass) vkDestroyRenderPass(device, m_mainRenderPass, nullptr);

        if (m_shadowFramebuffer) vkDestroyFramebuffer(device, m_shadowFramebuffer, nullptr);
        if (m_shadowSampledView) vkDestroyImageView(device, m_shadowSampledView, nullptr);
        if (m_shadowAttachmentView) vkDestroyImageView(device, m_shadowAttachmentView, nullptr);
        if (m_shadowImage) vkDestroyImage(device, m_shadowImage, nullptr);
        if (m_shadowMemory) vkFreeMemory(device, m_shadowMemory, nullptr);
        if (m_shadowRenderPass) vkDestroyRenderPass(device, m_shadowRenderPass, nullptr);

        m_mainPipeline = VK_NULL_HANDLE;
        m_shadowPipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_mainFramebuffers.clear();
        m_colorViews.clear();
        m_sceneDepthView = VK_NULL_HANDLE;
        m_sceneDepthImage = VK_NULL_HANDLE;
        m_sceneDepthMemory = VK_NULL_HANDLE;
        m_mainRenderPass = VK_NULL_HANDLE;
        m_shadowFramebuffer = VK_NULL_HANDLE;
        m_shadowSampledView = VK_NULL_HANDLE;
        m_shadowAttachmentView = VK_NULL_HANDLE;
        m_shadowImage = VK_NULL_HANDLE;
        m_shadowMemory = VK_NULL_HANDLE;
        m_shadowRenderPass = VK_NULL_HANDLE;
        m_scene = ShadowSceneData{};
        m_context = nullptr;
    }

    // --- shared by both passes ---
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }
    const ShadowSceneData& Scene() const { return m_scene; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- shadow pass (pass 1: depth from the light) ---
    VkPipeline ShadowPipeline() const { return m_shadowPipeline; }
    VkRenderPass ShadowRenderPass() const { return m_shadowRenderPass; }
    VkFramebuffer ShadowFramebuffer() const { return m_shadowFramebuffer; }
    VkImage ShadowMapImage() const { return m_shadowImage; }

    // --- main pass (pass 2: camera view, samples the shadow map) ---
    VkPipeline MainPipeline() const { return m_mainPipeline; }
    VkRenderPass MainRenderPass() const { return m_mainRenderPass; }
    const std::vector<VkFramebuffer>& MainFramebuffers() const { return m_mainFramebuffers; }
    VkDescriptorSet DescriptorSet() const { return m_descriptorSet; }

private:
    // =======================================================================
    // 1. Shadow map: 1024x1024 D32_SFLOAT device-local image created in UNDEFINED.
    //    One image, two views:
    //      * m_shadowAttachmentView -> the shadow pass's depth attachment (framebuffer)
    //      * m_shadowSampledView    -> the main pass's SAMPLED_IMAGE at set 0 binding 0
    //    The image usage must contain BOTH DEPTH_STENCIL_ATTACHMENT_BIT (pass 1 writes it)
    //    and SAMPLED_BIT (pass 2 reads it); missing SAMPLED_BIT makes descriptor validation fail
    //    and sampling undefined.
    // =======================================================================
    void CreateShadowMap() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kShadowMapFormat;
        imageInfo.extent = {kShadowMapSize, kShadowMapSize, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_shadowImage));

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_shadowImage, &requirements);
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = requirements.size;
        alloc.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_shadowMemory));
        VK_CHECK(vkBindImageMemory(device, m_shadowImage, m_shadowMemory, 0));

        auto makeShadowView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kShadowMapFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeShadowView(m_shadowImage, m_shadowAttachmentView);
        makeShadowView(m_shadowImage, m_shadowSampledView);

        LOG_INFO("[ShadowMap] %ux%u D32_SFLOAT shadow map created (depth attachment view for the shadow pass + sampled view for the main pass)",
                 kShadowMapSize, kShadowMapSize);
    }

    // =======================================================================
    // 2. Shadow pass render pass: ONE attachment (the shadow map depth), NO color attachment.
    //    D3D12 twin: OMSetRenderTargets(0, nullptr, &shadowDsv) + ClearDepthStencilView(..., 1.0f).
    //      loadOp  = CLEAR       -> every frame starts from 1.0 (far)
    //      storeOp = STORE       -> the depth must survive the pass; the main pass samples it
    //      stencil ops DONT_CARE -> no stencil component is used
    //      initialLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL (the frame's first barrier put it
    //                      there), finalLayout stays DEPTH_STENCIL_ATTACHMENT_OPTIMAL; the
    //                      explicit barrier in ShadowMapDemo.h then moves it to SHADER_READ_ONLY.
    //    Subpass has colorAttachmentCount = 0, pColorAttachments = nullptr, and the depth ref.
    //    No subpass dependency is needed here: the external -> subpass ordering is expressed by
    //    the explicit barrier between the shadow map writes/reads in the command buffer.
    // =======================================================================
    void CreateShadowRenderPassAndFramebuffer() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription depth{};
        depth.format = kShadowMapFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 0; // the depth attachment is attachment index 0 in this pass
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 0;
        subpass.pColorAttachments = nullptr;
        subpass.pDepthStencilAttachment = &depthRef;

        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 1;
        info.pAttachments = &depth;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_shadowRenderPass));

        const VkImageView attachment = m_shadowAttachmentView;
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_shadowRenderPass;
        fbInfo.attachmentCount = 1;
        fbInfo.pAttachments = &attachment;
        fbInfo.width = kShadowMapSize;
        fbInfo.height = kShadowMapSize;
        fbInfo.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_shadowFramebuffer));
    }

    // =======================================================================
    // 3. Main pass: own render pass with TWO attachments — swap chain color + scene depth —
    //    exactly the depth_test setup, built from views over the swap chain images.
    //    D3D12 twin: OMSetRenderTargets(1, &rtv, &sceneDsv) + ClearRenderTargetView + ClearDepthStencilView.
    //    Scene depth is D32_SFLOAT at window size, used only as a depth attachment.
    // =======================================================================
    void CreateMainRenderPassAndFramebuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        VkAttachmentDescription depth{};
        depth.format = kSceneDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        VkSubpassDependency dependency{};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; // the shadow map is read by the PS
        dependency.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        const VkAttachmentDescription attachments[2] = {color, depth};
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 2;
        info.pAttachments = attachments;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 1;
        info.pDependencies = &dependency;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_mainRenderPass));

        // Scene depth resources (attachment only).
        VkImageCreateInfo depthImageInfo{};
        depthImageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthImageInfo.imageType = VK_IMAGE_TYPE_2D;
        depthImageInfo.format = kSceneDepthFormat;
        depthImageInfo.extent = {extent.width, extent.height, 1};
        depthImageInfo.mipLevels = 1;
        depthImageInfo.arrayLayers = 1;
        depthImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        depthImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthImageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depthImageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depthImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &depthImageInfo, nullptr, &m_sceneDepthImage));

        VkMemoryRequirements depthRequirements{};
        vkGetImageMemoryRequirements(device, m_sceneDepthImage, &depthRequirements);
        VkMemoryAllocateInfo depthAlloc{};
        depthAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAlloc.allocationSize = depthRequirements.size;
        depthAlloc.memoryTypeIndex = FindMemoryType(physical, depthRequirements.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &depthAlloc, nullptr, &m_sceneDepthMemory));
        VK_CHECK(vkBindImageMemory(device, m_sceneDepthImage, m_sceneDepthMemory, 0));

        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = m_sceneDepthImage;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = kSceneDepthFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthViewInfo.subresourceRange.baseMipLevel = 0;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.baseArrayLayer = 0;
        depthViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &depthViewInfo, nullptr, &m_sceneDepthView));

        // Color views over the swap chain images (same as depth_test).
        uint32_t count = 0;
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, nullptr));
        std::vector<VkImage> images(count);
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, images.data()));

        m_colorViews.resize(images.size(), VK_NULL_HANDLE);
        m_mainFramebuffers.resize(images.size(), VK_NULL_HANDLE);
        for (size_t i = 0; i < images.size(); ++i) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = images[i];
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = m_context->SwapChainFormat();
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &m_colorViews[i]));

            const VkImageView framebufferAttachments[2] = {m_colorViews[i], m_sceneDepthView};
            VkFramebufferCreateInfo fbInfo{};
            fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbInfo.renderPass = m_mainRenderPass;
            fbInfo.attachmentCount = 2;
            fbInfo.pAttachments = framebufferAttachments;
            fbInfo.width = extent.width;
            fbInfo.height = extent.height;
            fbInfo.layers = 1;
            VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_mainFramebuffers[i]));
        }
    }

    // =======================================================================
    // 4. Scene geometry: BuildShadowScene() produces all 4 objects in one vertex/index buffer pair
    //    (76 vertices x 36 bytes, 114 uint16 indices), uploaded once in Init in host-visible +
    //    coherent memory (D3D12: UPLOAD-heap buffers).
    // =======================================================================
    void CreateSceneGeometry() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        m_scene = BuildShadowScene();

        const VkDeviceSize vbSize = m_scene.vertices.size() * sizeof(ShadowVertex);
        void* mapped = nullptr;
        CreateHostBuffer(device, physical, vbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_vertexBuffer, m_vertexMemory, &mapped);
        std::memcpy(mapped, m_scene.vertices.data(), static_cast<size_t>(vbSize));
        vkUnmapMemory(device, m_vertexMemory);

        const VkDeviceSize ibSize = m_scene.indices.size() * sizeof(std::uint16_t);
        mapped = nullptr;
        CreateHostBuffer(device, physical, ibSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         m_indexBuffer, m_indexMemory, &mapped);
        std::memcpy(mapped, m_scene.indices.data(), static_cast<size_t>(ibSize));
        vkUnmapMemory(device, m_indexMemory);

        LOG_INFO("[ShadowMap] scene uploaded: %zu vertices (%zu bytes), %zu indices, 4 draw objects (ground, cube, pillar, box)",
                 m_scene.vertices.size(), sizeof(ShadowVertex), m_scene.indices.size());
    }

    // =======================================================================
    // 5. Comparison sampler (set 0 binding 1; D3D12: static sampler s0 in the root signature):
    //      magFilter/minFilter = NEAREST, mipmapMode = NEAREST  (D3D12: COMPARISON_..._POINT)
    //      addressMode U/V/W   = CLAMP_TO_EDGE                  (D3D12: CLAMP)
    //      compareEnable = VK_TRUE, compareOp = LESS_OR_EQUAL   (D3D12: COMPARISON_FUNC_LESS_EQUAL)
    //      anisotropy off, maxAnisotropy 1.0
    //    Why the filter must be NEAREST: with compareEnable the sampler runs a depth comparison per
    //    texel; the shared HLSL's 3x3 SampleCmpLevelZero loop already does the PCF, so each tap
    //    returns 0/1 and the filtering is the 9-tap average. CLAMP + clear value 1.0 keeps taps
    //    outside the map at "lit".
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_NEAREST;
        info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;
        info.maxAnisotropy = 1.0f;
        info.compareEnable = VK_TRUE;                      // depth comparison sampler
        info.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;      // refDepth <= storedDepth -> lit (1.0)
        info.minLod = 0.0f;
        info.maxLod = 0.0f;                                // single mip: only LOD 0 exists
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        info.unnormalizedCoordinates = VK_FALSE;
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 6. Descriptor set layout + pool + set for the main pass:
    //      binding 0: SAMPLED_IMAGE (gShadowMap at [[vk::binding(0, 0)]]) FRAGMENT
    //      binding 1: SAMPLER       (gShadowSampler at [[vk::binding(1, 0)]]) FRAGMENT
    //    Two separate bindings, NOT a combined image sampler: the HLSL declares a Texture2D and a
    //    SamplerComparisonState as two objects, and dxc emits an OpTypeImage + OpTypeSampler.
    //    D3D12 twin: t0 SRV in a shader-visible descriptor table + static sampler s0.
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 2;
        layoutInfo.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

        VkDescriptorPoolSize poolSizes[2]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        poolSizes[0].descriptorCount = 1;
        poolSizes[1].type = VK_DESCRIPTOR_TYPE_SAMPLER;
        poolSizes[1].descriptorCount = 1;
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 2;
        poolInfo.pPoolSizes = poolSizes;
        VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_descriptorPool));

        VkDescriptorSetAllocateInfo setAlloc{};
        setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        setAlloc.descriptorPool = m_descriptorPool;
        setAlloc.descriptorSetCount = 1;
        setAlloc.pSetLayouts = &m_descriptorSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_descriptorSet));

        VkDescriptorImageInfo imageInfo{};
        imageInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
        imageInfo.imageView = m_shadowSampledView;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // matches the barrier after pass 1

        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // imageView / imageLayout ignored for SAMPLER

        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = m_descriptorSet;
        writes[0].dstBinding = 0;
        writes[0].dstArrayElement = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[0].pImageInfo = &imageInfo;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = m_descriptorSet;
        writes[1].dstBinding = 1;
        writes[1].dstArrayElement = 0;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[1].pImageInfo = &samplerInfo;
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
    }

    // =======================================================================
    // 7. One pipeline layout + two pipelines:
    //      shadow : ONLY the vertex stage (shaders/shadow_map_depth.vs.spv), render pass = shadow
    //               render pass (depth only, 0 color attachments), viewport 1024x1024, depth test
    //               LESS + write on, cull BACK + front CCW, no blending.
    //      main   : VS + PS (shaders/shadow_map.vs.spv / shadow_map.ps.spv), render pass = main
    //               render pass (swap-chain color + scene depth), viewport = window size, same
    //               raster/depth state, opaque blend state.
    //    Shared layout: push constants 192 B visible to VERTEX + descriptor set 0 (both stages
    //    listed as FRAGMENT in the set layout). The shadow pipeline uses the same layout but never
    //    binds set 0 — like D3D12's single root signature whose SRV table is only bound in pass 2.
    //    Vertex input, binding 0, stride 36 (ShadowVertex):
    //      main   pipeline (mainVertexInput):   location 0 = POSITION @ 0,
    //                                           location 1 = COLOR    @ 12,
    //                                           location 2 = NORMAL   @ 24
    //      shadow pipeline (shadowVertexInput): ONLY location 0 = POSITION @ 0. The depth VS never
    //          reads color/normal, dxc strips them from the SPIR-V input list, and declaring unused
    //          attributes makes the validation layer warn at pipeline creation.
    //    Both pipelines bind the same 36-byte-stride vertex buffer, so the shadow VS computes the
    //    light clip from the same vertices as the main pass.
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(ShadowConstants);
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &m_descriptorSetLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        auto makeShaderModule = [device](const std::vector<std::uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
            return module;
        };

        // --- shared pipeline state ---
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        const VkVertexInputBindingDescription vertexBinding =
            common::VertexBindingDescription(sizeof(ShadowVertex));
        const VkVertexInputAttributeDescription mainAttributes[3] = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, position))},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, color))},
            {2, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, normal))},
        };
        VkPipelineVertexInputStateCreateInfo mainVertexInput{};
        mainVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        mainVertexInput.vertexBindingDescriptionCount = 1;
        mainVertexInput.pVertexBindingDescriptions = &vertexBinding;
        mainVertexInput.vertexAttributeDescriptionCount = 3;
        mainVertexInput.pVertexAttributeDescriptions = mainAttributes;

        // The shadow VS (shaders/shadow_map_depth.hlsl) only declares POSITION.
        const VkVertexInputAttributeDescription shadowAttributes[1] = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, position))},
        };
        VkPipelineVertexInputStateCreateInfo shadowVertexInput{};
        shadowVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        shadowVertexInput.vertexBindingDescriptionCount = 1;
        shadowVertexInput.pVertexBindingDescriptions = &vertexBinding;
        shadowVertexInput.vertexAttributeDescriptionCount = 1;
        shadowVertexInput.pVertexAttributeDescriptions = shadowAttributes;

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.sampleShadingEnable = VK_FALSE;

        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;

        // -------- shadow pipeline: depth-only, VS only, 1024x1024 viewport --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/shadow_map_depth.vs.spv");
            VkShaderModule vs = makeShaderModule(vsCode);

            VkPipelineShaderStageCreateInfo stage{};
            stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
            stage.module = vs;
            stage.pName = "main";

            // Negative-height viewport (project convention): light NDC y = +1 -> texel row 0 = v 0.
            VkViewport viewport{};
            viewport.x = 0.0f;
            viewport.y = static_cast<float>(kShadowMapSize);
            viewport.width = static_cast<float>(kShadowMapSize);
            viewport.height = -static_cast<float>(kShadowMapSize);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            VkRect2D scissor{};
            scissor.offset = {0, 0};
            scissor.extent = {kShadowMapSize, kShadowMapSize};
            VkPipelineViewportStateCreateInfo viewportState{};
            viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewportState.viewportCount = 1;
            viewportState.pViewports = &viewport;
            viewportState.scissorCount = 1;
            viewportState.pScissors = &scissor;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_BACK_BIT;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE; // bias lives in the shared PS as kShadowBias
            raster.lineWidth = 1.0f;

            // No color attachments in the shadow render pass: zero blend attachments and no
            // fragment stage. Depth still goes through the depth test/write state above.
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = 0;
            blend.pAttachments = nullptr;

            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.stageCount = 1;
            info.pStages = &stage;
            info.pVertexInputState = &shadowVertexInput;
            info.pInputAssemblyState = &inputAssembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depthStencil;
            info.pColorBlendState = &blend;
            info.layout = m_pipelineLayout;
            info.renderPass = m_shadowRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_shadowPipeline));
            LOG_INFO("Shadow PSO created (Vulkan depth-only pipeline, VS %zu bytes, format D32_SFLOAT)",
                     vsCode.size());

            vkDestroyShaderModule(device, vs, nullptr);
        }

        // -------- main pipeline: VS + PS, swap-chain color + scene depth --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.ps.spv");
            VkShaderModule vs = makeShaderModule(vsCode);
            VkShaderModule ps = makeShaderModule(psCode);

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps;
            stages[1].pName = "main";

            VkViewport viewport{};
            viewport.x = 0.0f;
            viewport.y = static_cast<float>(extent.height);
            viewport.width = static_cast<float>(extent.width);
            viewport.height = -static_cast<float>(extent.height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            VkRect2D scissor{};
            scissor.offset = {0, 0};
            scissor.extent = extent;
            VkPipelineViewportStateCreateInfo viewportState{};
            viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewportState.viewportCount = 1;
            viewportState.pViewports = &viewport;
            viewportState.scissorCount = 1;
            viewportState.pScissors = &scissor;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_BACK_BIT;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineColorBlendAttachmentState blendAttachment{};
            blendAttachment.blendEnable = VK_FALSE;
            blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = 1;
            blend.pAttachments = &blendAttachment;

            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &mainVertexInput;
            info.pInputAssemblyState = &inputAssembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depthStencil;
            info.pColorBlendState = &blend;
            info.layout = m_pipelineLayout;
            info.renderPass = m_mainRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_mainPipeline));
            LOG_INFO("Main PSO created (Vulkan VS %zu bytes, PS %zu bytes, comparison sampler LESS_EQUAL/NEAREST/CLAMP)",
                     vsCode.size(), psCode.size());

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }
    }

    // -----------------------------------------------------------------------
    // Small helpers
    // -----------------------------------------------------------------------
    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("Vulkan: no memory type satisfies the requested resource properties");
    }

    static void CreateHostBuffer(VkDevice device, VkPhysicalDevice physical, VkDeviceSize size,
                                 VkBufferUsageFlags usage, VkBuffer& outBuffer, VkDeviceMemory& outMemory,
                                 void** outMapped) {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = size;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VK_CHECK(vkCreateBuffer(device, &info, nullptr, &outBuffer));

        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, outBuffer, &req);
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &outMemory));
        VK_CHECK(vkBindBufferMemory(device, outBuffer, outMemory, 0));
        if (outMapped) {
            VK_CHECK(vkMapMemory(device, outMemory, 0, size, 0, outMapped));
        }
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    // Shadow map: one image, two views, one depth-only render pass + framebuffer.
    VkImage m_shadowImage = VK_NULL_HANDLE;
    VkDeviceMemory m_shadowMemory = VK_NULL_HANDLE;
    VkImageView m_shadowAttachmentView = VK_NULL_HANDLE;
    VkImageView m_shadowSampledView = VK_NULL_HANDLE;
    VkRenderPass m_shadowRenderPass = VK_NULL_HANDLE;
    VkFramebuffer m_shadowFramebuffer = VK_NULL_HANDLE;

    // Main pass: swap-chain color views + scene depth + render pass + framebuffers.
    VkRenderPass m_mainRenderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews;
    VkImage m_sceneDepthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_sceneDepthMemory = VK_NULL_HANDLE;
    VkImageView m_sceneDepthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_mainFramebuffers;

    // Scene geometry.
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // Main pass: comparison sampler + descriptor set 0 (shadow map sampled image + sampler).
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    // One shared layout, two pipelines.
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_shadowPipeline = VK_NULL_HANDLE;
    VkPipeline m_mainPipeline = VK_NULL_HANDLE;

    ShadowSceneData m_scene;
};

} // namespace demo