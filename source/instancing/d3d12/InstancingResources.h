// ---------------------------------------------------------------------------
// [实例化] D3D12 资源 —— 创建与一次性上传
//
// 故意从 InstancingDemo.h 拆出（与 TextureSamplingResources.h 相同模式）：本文件负责
// Init() 中只创建一次的内容 —— 根签名、深度目标、8 顶点立方体缓冲、36 索引缓冲、
// 125 条逐实例缓冲（矩阵 + 颜色只生成一次，之后不再触碰）、PSO 和命令列表。
// InstancingDemo.h 只更新唯一的共享 field-rotation 矩阵并录制帧。
//
// 实例化相关部分的 D3D12 <-> Vulkan 对应关系：
//   输入槽 0：VertexP（8 个角点，逐顶点，步长 12）       <-> binding 0，逐顶点，步长 12
//   输入槽 1：InstanceData（125 条记录，逐实例，步长 80，step rate 1）
//                                                      <-> binding 1，VK_VERTEX_INPUT_RATE_INSTANCE，步长 80
//   INSTANCE0..3（4 x R32G32B32A32，槽 1）              <-> location 1..4（R32G32B32A32_SFLOAT，binding 1）
//   COLOR（R32G32B32A32，槽 1）                         <-> location 5
//   IASetVertexBuffers(0, 2, {vertexView, instanceView}) <-> vkCmdBindVertexBuffers(0, 2, {vb, instances}, {0, 0})
//   DrawIndexedInstanced(36, 125, 0, 0, 0)               <-> vkCmdDrawIndexed(36, 125, 0, 0, 0)
//   b0 根常量，32 个 DWORD = 128 字节                    <-> push constants，128 字节，VERTEX
//   b0 = { float4x4 viewProj; float4x4 fieldRotation; }
//
// 实例生成契约（两个后端共享同一实现：
// source/common/DemoAssets.h 中的 common::GenerateInstancingData / common::MakeInstanceData，
// 因此 D3D12 与 Vulkan 示例上传逐位相同的 10,000 字节实例缓冲）：
//   * 5x5x5 网格，kGridSpacing = 2.0，以原点为中心：(ix-2)*2、(iy-2)*2、(iz-2)*2，
//     ix、iy、iz ∈ 0..4（x 方向最快：index = (iz * 5 + iy) * 5 + ix）。
//   * 确定性 xorshift32 PRNG，种子 0x12345678u（std::rand() 由实现定义，
//     不同编译器可能生成不同场景；xorshift32 在任何地方都逐位相同）。
//   * 每个实例按固定顺序取七个随机数（scaleX/Y/Z、angleY、colorR/G/B）。
//   * CPU 模型矩阵 M = T(grid) * RotateY(angleY) * Scale(sx, sy, sz)（列向量约定）；
//     InstanceData.transform 把 M 的四个列存为四个 float4 行（转置矩阵），
//     使 instancing.hlsl 可以直接左乘行向量。
//   完整契约与精确公式见 DemoAssets.h。
//
// 相机 / 全局常量（同样与 Vulkan 孪生实现共享）：
//   view       = LookAt({9.0, 7.2, 11.5}, {0, 0, 0}, {0, 1, 0})
//   projection = Perspective(0.9 rad, 1280/720, 0.1, 100)
//   viewProj   = projection * view，只计算一次
//   fieldRotation = RotateY(time * kFieldSpinSpeed)，每帧更新一次（kFieldSpinSpeed = 0.25 rad/s）
//   立方体索引与 depth_test 相同：8 个角点 / 36 个索引（从外侧看 CCW）。
// ---------------------------------------------------------------------------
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
#include "DemoAssets.h"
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
    static constexpr float kFieldSpinSpeed = 0.25f; // rad/s, whole-field rotation around world Y

    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // same as depth_test
    static constexpr UINT kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // [-1, 1]^3 中的 8 个立方体角点（角点顺序/绕序与 depth_test 相同）。VertexP 只含
    // 位置：逐实例颜色 + VS 中廉价的位置明暗取代了法线。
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

    // 36 个 uint16 索引，从外侧看每个面均为 CCW（与 depth_test 完全相同）。PSO
    // 保持 FrontCounterClockwise = TRUE + CullMode = BACK，因此这些是正面。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // b0 常量，128 字节 = 32 个 DWORD（D3D12 根常量 <-> Vulkan push constants）。
    // 两个矩阵都是普通 CommonMath 行主序 float4x4 原样上传；HLSL 默认
    // 列主序布局会转置读取，因此 VS 左乘行向量：
    //   world = mul(mul(localPos, model), fieldRotation)；clip = mul(world, viewProj)。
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

    // 为当前帧槽重置 demo 命令列表。重置后的命令列表会忘记根签名和 PSO，
    // 因此 InstancingDemo.h 在录制时会重新绑定两者。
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

    // b0 常量的固定部分：该相机对应的 view * projection。调用方复制它，
    // 每帧覆盖 fieldRotation 后再传给 SetGraphicsRoot32BitConstants。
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
    // 确定性逐实例数据由 common::GenerateInstancingData 在 Init 中生成一次
    // （common/DemoAssets.h，与 Vulkan 孪生实现共享）—— 这里没有本地副本，
    // 因此两个后端不会漂移。

    // UPLOAD 堆：CPU 写一次，GPU 直接读取；很小的静态几何/实例数据无需
    // staging 拷贝（10 KB 用 DEFAULT + CopyBufferRegion 反而小题大做）。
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
    // 1. 根签名：一个根参数，b0 根常量共 32 个 DWORD = 128 字节
    //    （{ viewProj, fieldRotation }，两者都只由顶点着色器读取）。
    //    没有 SRV/UAV/采样器：实例数据经输入装配器进入，而不是描述符。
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
    // 2. 深度目标 + DSV（同 depth_test：125 个重叠立方体需要 LESS 深度测试
    //    和深度写入，否则远处立方体会覆盖近处立方体）。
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
    // 3. 立方体几何（所有实例共享）：8 个 VertexP（96 字节）+ 36 个 uint16 索引（72 字节）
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
    // 4. 实例缓冲：125 x 80 字节 = 10,000 字节，放在 UPLOAD 堆，只写入一次。
    //    D3D12 每个输入槽只有一种 step rate，因此立方体顶点留在槽 0（逐顶点），
    //    本缓冲绑定为槽 1（逐实例，VertexPInstancingInputLayout 中 InstanceDataStepRate = 1）。
    //    没有逐帧上传，也没有逐实例绘制调用。
    // =======================================================================
    void CreateInstances() {
        const std::vector<common::InstanceData> instances = common::GenerateInstancingData(kGridDim, kGridSpacing);
        // gridDim 5 x 5 x 5 -> 正好 kInstanceCount（125）条记录，10,000 字节。

        const UINT bufferSize = static_cast<UINT>(instances.size() * sizeof(common::InstanceData));
        CreateUploadBuffer(bufferSize, &m_instanceBuffer);
        void* mapped = nullptr;
        HR(m_instanceBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, instances.data(), bufferSize);
        m_instanceBuffer->Unmap(0, nullptr);

        m_instanceBufferView.BufferLocation = m_instanceBuffer->GetGPUVirtualAddress();
        m_instanceBufferView.SizeInBytes = bufferSize;
        m_instanceBufferView.StrideInBytes = sizeof(common::InstanceData); // 80 bytes per instance

        LOG_INFO("[Instancing] %u instances uploaded (%u bytes, stride %zu, InstanceDataStepRate 1): 8-vertex cube + 36 indices -> one DrawIndexedInstanced per frame",
                 kInstanceCount, bufferSize, sizeof(common::InstanceData));
    }

    // =======================================================================
    // 5. PSO：实例化输入布局（槽 0 顶点，槽 1 实例），光栅化/深度状态与
    //    depth_test、texture_sampling 相同（BACK 剔除，CCW 正面，D32 LESS + 深度写入）。
    // =======================================================================
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/instancing.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/instancing.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // 来自 Vertex.h 的 POSITION（槽 0，逐顶点）+ INSTANCE0..3 + COLOR（槽 1，逐实例）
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
