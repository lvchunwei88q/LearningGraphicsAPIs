// ---------------------------------------------------------------------------
// [Instancing] D3D12 resources — creation and one-time upload
//
// Split from InstancingDemo.h on purpose (same pattern as TextureSamplingResources.h): this file
// owns everything created once in Init() — root signature, depth target, the 8-vertex cube buffer,
// the 36-index buffer, the 125-entry per-instance buffer (matrices + colors are generated ONCE and
// never touched again), PSO and command list. InstancingDemo.h only updates the single shared
// field-rotation matrix and records the frame.
//
// D3D12 <-> Vulkan mapping for the instancing-specific pieces:
//   input slot 0: VertexP (8 corners, per vertex, stride 12)       <-> binding 0, per-vertex, stride 12
//   input slot 1: InstanceData (125 records, per instance, stride 80, step rate 1)
//                                                                 <-> binding 1, VK_VERTEX_INPUT_RATE_INSTANCE, stride 80
//   INSTANCE0..3 (4 x R32G32B32A32, slot 1)                        <-> locations 1..4 (R32G32B32A32_SFLOAT, binding 1)
//   COLOR (R32G32B32A32, slot 1)                                   <-> location 5
//   IASetVertexBuffers(0, 2, {vertexView, instanceView})           <-> vkCmdBindVertexBuffers(0, 2, {vb, instances}, {0, 0})
//   DrawIndexedInstanced(36, 125, 0, 0, 0)                         <-> vkCmdDrawIndexed(36, 125, 0, 0, 0)
//   b0 root constants, 32 DWORDs = 128 bytes                       <-> push constants, 128 bytes, VERTEX
//   b0 = { float4x4 viewProj; float4x4 fieldRotation; }
//
// Instance generation contract (shared verbatim with the Vulkan twin so both backends produce the
// same 125 cubes and the same screenshot at --freeze-time):
//   * 5x5x5 grid, kGridSpacing = 2.0, centered on the origin: (ix-2)*2, (iy-2)*2, (iz-2)*2 for
//     ix, iy, iz in 0..4 (x fastest: index = (iz * 5 + iy) * 5 + ix).
//   * Deterministic xorshift32 PRNG seeded with 0x12345678u:
//       state ^= state << 13; state ^= state >> 17; state ^= state << 5;
//       nextFloat() = (state & 0x00FFFFFFu) / 16777216.0f   (in [0, 1))
//     Why not std::rand(): its sequence is implementation-defined, so MSVC and another compiler
//     could build different scenes; a fixed xorshift32 produces bit-identical values everywhere
//     and makes frozen screenshots reproducible.
//   * Per instance, consume SEVEN randoms in this exact order:
//       scaleX = 0.36 + 0.16 * r0, scaleY = 0.36 + 0.16 * r1, scaleZ = 0.36 + 0.16 * r2,
//       angleY = 2*pi * r3, colorR = 0.25 + 0.75 * r4, colorG = 0.25 + 0.75 * r5, colorB = 0.25 + 0.75 * r6.
//   * CPU model matrix M = T(grid) * RotateY(angleY) * Scale(scaleX, scaleY, scaleZ) (column-vector
//     convention, same as CommonMath). InstanceData.transform stores the four COLUMNS of M as its
//     four float4 rows (the transposed matrix), so instancing.hlsl can multiply row vectors directly:
//       col0 = ( c*sx, 0,  -s*sx, 0 )
//       col1 = ( 0,    sy, 0,      0 )
//       col2 = ( s*sz, 0,  c*sz,  0 )
//       col3 = ( tx,   ty, tz,     1 )
//     color = (colorR, colorG, colorB, 1).
//
// Camera / global constants (also shared with the Vulkan twin):
//   view       = LookAt({9.0, 7.2, 11.5}, {0, 0, 0}, {0, 1, 0})
//   projection = Perspective(0.9 rad, 1280/720, 0.1, 100)
//   viewProj   = projection * view, computed once
//   fieldRotation = RotateY(time * kFieldSpinSpeed) updated once per frame (kFieldSpinSpeed = 0.25 rad/s)
//   Cube indices are the same 8-corner / 36-index cube as depth_test (CCW from outside).
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class InstancingResources {
public:
    static constexpr UINT kGridDim = 5;
    static constexpr UINT kInstanceCount = kGridDim * kGridDim * kGridDim; // 125 cubes
    static constexpr float kGridSpacing = 2.0f; // world units between neighboring grid cells
    static constexpr int kGridCenter = static_cast<int>(kGridDim / 2); // index 2 -> coordinate 0
    static constexpr float kFieldSpinSpeed = 0.25f; // rad/s, whole-field rotation around world Y

    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // same as depth_test
    static constexpr UINT kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 cube corners in [-1, 1]^3 (same corner order / winding as depth_test). VertexP is
    // position-only: per-instance color + the VS's cheap position shade replace a normal.
    static constexpr common::VertexP kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}}, // 0
        {{ 1.0f, -1.0f, -1.0f}}, // 1
        {{ 1.0f,  1.0f, -1.0f}}, // 2
        {{-1.0f,  1.0f, -1.0f}}, // 3
        {{-1.0f, -1.0f,  1.0f}}, // 4
        {{ 1.0f, -1.0f,  1.0f}}, // 5
        {{ 1.0f,  1.0f,  1.0f}}, // 6
        {{-1.0f,  1.0f,  1.0f}}, // 7
    };

    // 36 uint16 indices, every face CCW when seen from OUTSIDE (identical to depth_test). The PSO
    // keeps FrontCounterClockwise = TRUE + CullMode = BACK, so these are the front faces.
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // b0 constants, 128 bytes = 32 DWORDs (D3D12 root constants <-> Vulkan push constants).
    // Both matrices are plain CommonMath row-major float4x4 uploaded raw; HLSL's default
    // column-major layout reads them transposed, so the VS multiplies row vectors:
    //   world = mul(mul(localPos, model), fieldRotation); clip = mul(world, viewProj).
    struct SceneConstants {
        common::float4x4 viewProj;      // P * V, fixed (computed once in Init)
        common::float4x4 fieldRotation; // RotateY(time * kFieldSpinSpeed), one matrix per frame
    };
    static_assert(sizeof(SceneConstants) == 128, "SceneConstants must be 128 bytes (32 root constants)");

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateDepthBuffer();
        CreateGeometry();
        CreateInstances();
        CreatePipelineState();
        CreateCommandList();
    }

    // Resets the demo command list for this frame slot. A reset command list forgets its root
    // signature and PSO, so InstancingDemo.h binds both while recording.
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_rootSignature.Reset();
        m_instanceBuffer.Reset();
        m_vertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_depthBuffer.Reset();
        m_dsvHeap.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_context = nullptr;
    }

    // Fixed part of the b0 constants: view * projection for this camera. The caller copies this
    // and overwrites fieldRotation each frame before calling SetGraphicsRoot32BitConstants.
    static SceneConstants MakeBaseSceneConstants(UINT width, UINT height) {
        const common::float4x4 view = common::LookAt(
            {9.0f, 7.2f, 11.5f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(width) / static_cast<float>(height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);

        SceneConstants constants{};
        constants.viewProj = common::Multiply(projection, view);
        constants.fieldRotation = common::Identity();
        return constants;
    }

    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* PipelineState() const { return m_pipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const { return m_dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_VERTEX_BUFFER_VIEW& InstanceBufferView() const { return m_instanceBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

private:
    // =======================================================================
    // Deterministic per-instance data, generated ONCE in Init (CPU per-frame cost for the 125
    // instance matrices is zero afterwards). See the contract at the top of this file.
    // =======================================================================
    static common::InstanceData MakeInstance(float tx, float ty, float tz,
                                             float sx, float sy, float sz, float angleY,
                                             float r, float g, float b) {
        const float c = std::cos(angleY);
        const float s = std::sin(angleY);

        // Columns of M = T * RotateY(angleY) * S (column-vector convention). Storing the columns
        // as rows makes HLSL's float4x4(INSTANCE0..3) equal M^T, so mul(v, model) == M * v.
        common::InstanceData data{};
        data.transform[0] = c * sx;  data.transform[1] = 0.0f; data.transform[2] = -s * sx; data.transform[3] = 0.0f;
        data.transform[4] = 0.0f;    data.transform[5] = sy;   data.transform[6] = 0.0f;    data.transform[7] = 0.0f;
        data.transform[8] = s * sz;  data.transform[9] = 0.0f; data.transform[10] = c * sz; data.transform[11] = 0.0f;
        data.transform[12] = tx;     data.transform[13] = ty;  data.transform[14] = tz;     data.transform[15] = 1.0f;

        data.color[0] = r;
        data.color[1] = g;
        data.color[2] = b;
        data.color[3] = 1.0f;
        return data;
    }

    static void GenerateInstances(common::InstanceData (&instances)[kInstanceCount]) {
        // xorshift32: tiny, deterministic and integer-only, so every compiler/backend produces the
        // exact same 125 instances (std::rand()'s sequence is implementation-defined).
        std::uint32_t state = 0x12345678u;
        auto nextU32 = [&state]() {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        };
        auto nextFloat = [&nextU32]() {
            return static_cast<float>(nextU32() & 0x00FFFFFFu) / 16777216.0f; // [0, 1)
        };

        std::size_t index = 0;
        for (UINT iz = 0; iz < kGridDim; ++iz) {
            for (UINT iy = 0; iy < kGridDim; ++iy) {
                for (UINT ix = 0; ix < kGridDim; ++ix) {
                    // Seven randoms per instance, fixed order (must match the Vulkan twin).
                    const float scaleX = 0.36f + 0.16f * nextFloat();
                    const float scaleY = 0.36f + 0.16f * nextFloat();
                    const float scaleZ = 0.36f + 0.16f * nextFloat();
                    const float angleY = 6.28318530718f * nextFloat(); // 2*pi: random Y orientation
                    const float r = 0.25f + 0.75f * nextFloat();
                    const float g = 0.25f + 0.75f * nextFloat();
                    const float b = 0.25f + 0.75f * nextFloat();

                    const float tx = static_cast<float>(static_cast<int>(ix) - kGridCenter) * kGridSpacing;
                    const float ty = static_cast<float>(static_cast<int>(iy) - kGridCenter) * kGridSpacing;
                    const float tz = static_cast<float>(static_cast<int>(iz) - kGridCenter) * kGridSpacing;
                    instances[index++] = MakeInstance(tx, ty, tz, scaleX, scaleY, scaleZ, angleY, r, g, b);
                }
            }
        }
    }

    // UPLOAD heap: CPU writes it once, GPU reads it directly; static tiny geometry/instances need
    // no staging copy (DEFAULT + CopyBufferRegion would be overkill at 10 KB).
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
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(outResource)));
    }

    // =======================================================================
    // 1. Root signature: one root parameter, b0 root constants of 32 DWORDs = 128 bytes
    //    ({ viewProj, fieldRotation }, both read only by the vertex shader).
    //    No SRV/UAV/sampler: instance data arrives through the input assembler, not descriptors.
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in instancing.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 32; // 32 * 4 = 128 bytes = sizeof(SceneConstants)
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1;
        desc.pParameters = &param;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. Depth target + DSV (same as depth_test: 125 overlapping cubes need the LESS depth test
    //    and depth writes, otherwise farther cubes would paint over nearer ones).
    // =======================================================================
    void CreateDepthBuffer() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = m_context->Width();
        depthDesc.Height = m_context->Height();
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kDepthFormat;
        clearValue.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearValue, IID_PPV_ARGS(&m_depthBuffer)));

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        heapDesc.NumDescriptors = 1;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, DsvHandle());
    }

    // =======================================================================
    // 3. Cube geometry (shared by all instances): 8 VertexP (96 bytes) + 36 uint16 indices (72 bytes)
    // =======================================================================
    void CreateGeometry() {
        const UINT vbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexP); // 12 bytes: float3 position only

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;
    }

    // =======================================================================
    // 4. Instance buffer: 125 x 80 bytes = 10,000 bytes in UPLOAD heap, written ONCE.
    //    D3D12 input slots each have a single step rate, so the cube vertices stay in slot 0
    //    (per vertex) and this buffer is bound as slot 1 (per instance, InstanceDataStepRate = 1
    //    in VertexPInstancingInputLayout). No per-frame upload, no per-instance draw call.
    // =======================================================================
    void CreateInstances() {
        common::InstanceData instances[kInstanceCount];
        GenerateInstances(instances);

        const UINT bufferSize = static_cast<UINT>(sizeof(instances));
        CreateUploadBuffer(bufferSize, &m_instanceBuffer);
        void* mapped = nullptr;
        HR(m_instanceBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, instances, bufferSize);
        m_instanceBuffer->Unmap(0, nullptr);

        m_instanceBufferView.BufferLocation = m_instanceBuffer->GetGPUVirtualAddress();
        m_instanceBufferView.SizeInBytes = bufferSize;
        m_instanceBufferView.StrideInBytes = sizeof(common::InstanceData); // 80 bytes per instance

        LOG_INFO("[Instancing] %u instances uploaded (%u bytes, stride %zu, InstanceDataStepRate 1): 8-vertex cube + 36 indices -> one DrawIndexedInstanced per frame",
                 kInstanceCount, bufferSize, sizeof(common::InstanceData));
    }

    // =======================================================================
    // 5. PSO: instancing input layout (slot 0 vertex, slot 1 instance), same rasterizer/depth state
    //    as depth_test and texture_sampling (BACK culling, CCW front, D32 LESS + depth write).
    // =======================================================================
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/instancing.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/instancing.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // POSITION (slot 0, per vertex) + INSTANCE0..3 + COLOR (slot 1, per instance) from Vertex.h
        desc.InputLayout = common::VertexPInstancingInputLayout();
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.RasterizerState.FrontCounterClockwise = TRUE;
        desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = FALSE;
        desc.RasterizerState.AntialiasedLineEnable = FALSE;
        desc.RasterizerState.ForcedSampleCount = 0;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.BlendState.RenderTarget[0];
        desc.BlendState.AlphaToCoverageEnable = FALSE;
        desc.BlendState.IndependentBlendEnable = FALSE;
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

        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        desc.DepthStencilState.StencilEnable = FALSE;
        desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        D3D12_DEPTH_STENCILOP_DESC keepOp{};
        keepOp.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.DepthStencilState.FrontFace = keepOp;
        desc.DepthStencilState.BackFace = keepOp;

        desc.NodeMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc = {1, 0};
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
        desc.DSVFormat = kDepthFormat;
        desc.pRootSignature = m_rootSignature.Get();

        HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO created (instancing: slot 0 per-vertex POSITION, slot 1 per-instance INSTANCE0..3 + COLOR, D32_FLOAT depth, back-face culling)");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_pipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_instanceBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_instanceBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo
