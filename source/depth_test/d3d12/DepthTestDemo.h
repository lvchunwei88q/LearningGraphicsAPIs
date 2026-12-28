// ---------------------------------------------------------------------------
// [深度测试] D3D12 示例 —— 旋转的 3D 立方体
//
// 相比 resource_binding 新增的内容：
//   1. 索引缓冲      : 8 个立方体顶点 + 36 个 uint16 索引（从外侧看每个面均为 CCW）
//   2. 深度缓冲      : D32_FLOAT，清为 1.0，LESS 测试，开启深度写入 -> 背面不会绘制
//   3. MVP           : model * view * projection（CommonMath.h：右手系，深度范围 0..1）
//   4. 背面剔除      : CullMode = BACK；FrontCounterClockwise = TRUE，使 CCW 面作为「正面」
//   5. 每帧常量      : 64 字节 { float4x4 mvp }，通过根常量 b0 传入（Vulkan：push constants）
//
// D3D12 <-> Vulkan 对应关系（Vulkan 孪生实现位于 source/depth_test/vulkan/）：
//   root signature b0（32 位常量）        <-> push constant 块（64 字节，VK_SHADER_STAGE_VERTEX_BIT）
//   D32_FLOAT 深度纹理 + DSV              <-> VkImage 深度附件 + VkImageView（aspect = DEPTH）
//   ClearDepthStencilView(1.0)             <-> 深度附件 loadOp CLEAR，clearValue {1.0}
//   DepthStencilState（LESS，开启写入）   <-> VkPipelineDepthStencilStateCreateInfo（LESS，开启写入）
//   CullMode BACK + FrontCounterClockwise  <-> cullMode BACK + frontFace = COUNTER_CLOCKWISE
//                                             （在 Vulkan 孪生实现的负高度视口上实测：
//                                             配 CLOCKWISE 会把立方体画成内外翻转）
//   IASetIndexBuffer + DrawIndexedInstanced <-> vkCmdBindIndexBuffer + vkCmdDrawIndexed
//   对后备缓冲显式 ResourceBarrier         <-> render pass 负责附件布局转换
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "AppCommon.h"
#include "Check.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class DepthTestDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateDepthBuffer();
        CreateBuffers();
        CreatePipelineState();
        CreateCommandList();
    }

    // info.time 驱动立方体旋转（与重构前的 demo 使用同一个时钟）。
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitForGpu() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown(d3d12::Context&) {
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_rootSignature.Reset();
        m_vertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_depthBuffer.Reset();
        m_dsvHeap.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
    }

private:
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // matches Vulkan VK_FORMAT_D32_FLOAT
    static constexpr UINT kCubeIndexCount = 36;                        // 6 faces * 2 triangles * 3 indices

    // 8 个立方体角点，位置在 [-1, 1]^3 内。每个角点的 RGB 颜色由其位置推导
    // （x -> 红，y -> 绿，z -> 蓝，并保持在 [0.25, 1.0]，避免某个角点在黑色清屏色上
    // 看不见），这样旋转时各个面可以区分。
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.00f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.00f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 个 uint16 索引：12 个三角形覆盖 6 个面。从立方体外部观察时每个面均按
    // 逆时针（CCW）绕序（右手系 cross(b-a, c-a) 指向外法线）。
    // PSO 设置了 FrontCounterClockwise = TRUE，因此这些是正面，每个面的另一侧会被剔除。
    // Vulkan 孪生实现实测同样需要 frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE：
    // 那边用 CLOCKWISE 会把立方体渲染成内外翻转（测量细节见 Vulkan 侧 DepthTestDemo.h）。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // 小工具：位于 UPLOAD 堆的缓冲 CPU 可写且 GPU 可直接读取，
    // 因此几百字节的静态几何数据可以直接 memcpy 进去，无需 staging 拷贝。
    // （对于很大或频繁更新的资源，用 DEFAULT 堆 + staging buffer + CopyBufferRegion 更合适。）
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
    // 1. 根签名：只有一个参数，b0 根常量保存 mvp（64 字节 = 16 个 DWORD）
    //    D3D12 根常量 <-> Vulkan push constants：两者都内联在命令流中，
    //    单个矩阵不需要 CBV/descriptor set 或 256 字节对齐的 upload buffer。
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in depth_test.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 bytes = sizeof(float4x4)
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; // only the vertex shader reads mvp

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
    // 2. 深度目标 + DSV
    //    纹理创建时就处于 DEPTH_WRITE 状态并一直保持：它只用作深度模板视图。
    //    D3D12 只在使用方式改变时才要求显式转换 —— 若在 pixel shader 中读取深度，
    //    需要 DEPTH_WRITE -> PIXEL_SHADER_RESOURCE，但本示例从不这样做，
    //    所以资源整个生命周期都不需要 barrier。
    //    DSV 堆只在 Init 中创建一次（窗口固定尺寸，无需逐帧/缩放时重建）。
    // =======================================================================
    void CreateDepthBuffer() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT; // depth data stays in GPU-local memory

        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = m_context->Width();
        depthDesc.Height = m_context->Height();
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; // required for use as a DSV

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kDepthFormat;
        clearValue.DepthStencil = {1.0f, 0}; // 1.0 = farthest depth (matches Vulkan's default clear)

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearValue, IID_PPV_ARGS(&m_depthBuffer)));

        // DSV 描述符堆：仅 CPU 使用（不对 shader 可见），深度目标占 1 个描述符。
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

    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }

    // =======================================================================
    // 3. 顶点缓冲 + 索引缓冲（Init 中一次上传）
    //    D3D12 没有自动索引缓冲；IA 阶段通过 IBV 读取索引
    //    （BufferLocation + SizeInBytes + DXGI_FORMAT_R16_UINT 表示 uint16 索引）。
    // =======================================================================
    void CreateBuffers() {
        const UINT vbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPC); // 24 bytes: float3 position + float3 color

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT; // one index = 2 bytes
    }

    // =======================================================================
    // 4. PSO：来自 Vertex.h 的顶点输入、背面剔除、LESS 深度测试 + 深度写入
    // =======================================================================
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};

        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // 顶点输入布局来自 common/Vertex.h：POSITION（float3，偏移 0）+ COLOR（float3，偏移 12）
        desc.InputLayout = common::VertexPCInputLayout();
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // 光栅化：背面剔除是本示例新增的状态。
        // D3D12 的 FrontCounterClockwise 默认是 FALSE（顺时针为正面）；立方体索引从外部看是
        // CCW，因此设为 TRUE。实测 Vulkan 孪生实现同样需要
        // frontFace = COUNTER_CLOCKWISE（在那边用 CLOCKWISE 会把立方体画成内外翻转）。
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

        // 混合：仍然关闭；每个字段都必须持有合法枚举值，否则 debug layer 会报错。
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

        // 深度/模板：开启深度测试、开启深度写入、LESS 比较（深度越小越近）。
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
        desc.DSVFormat = kDepthFormat; // must match the depth view + root signature (none)

        desc.pRootSignature = m_rootSignature.Get();
        HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO created (vertex shader: %zu bytes, pixel shader: %zu bytes)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    // =======================================================================
    // 每帧流程：更新 mvp -> 设置 RT+DSV -> 清屏 -> 绑定资源 -> DrawIndexed
    // =======================================================================
    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), m_pipelineState.Get()));

        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER toRenderTarget{};
        toRenderTarget.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRenderTarget.Transition.pResource = backBuffer;
        toRenderTarget.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        m_cmdList->ResourceBarrier(1, &toRenderTarget);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = DsvHandle();
        // OMSetRenderTargets 的第三个参数是深度模板视图；深度缓冲必须在这里绑定，
        // 否则深度测试/写入会静默失效。
        m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        m_cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);
        // 将深度清为 1.0（远平面），使立方体的每个片元都能通过第一次 LESS 测试。
        m_cmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        m_cmdList->RSSetViewports(1, &viewport);
        m_cmdList->RSSetScissorRects(1, &scissor);

        m_cmdList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_cmdList->SetPipelineState(m_pipelineState.Get());

        // MVP = P * V * W（列向量约定，因此最右侧矩阵先作用）。
        // 立方体绕 Y 旋转并绕 X 倾斜；两个角度都由时间推导，
        // 所以动画与帧率无关。
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));

        // 每帧把 16 个 DWORD 上传到根参数 0（b0）。D3D12 根常量
        // <-> Vulkan push constants：数据嵌入命令流，无需 CBV 或 UBO。
        m_cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        // 索引绘制：先绑定顶点缓冲，再绑定索引缓冲（IBV 是命令列表状态，
        // 每次 Reset 后都必须重新设置），然后绘制 36 个索引 = 12 个三角形。
        m_cmdList->IASetVertexBuffers(0, 1, &m_vertexBufferView);
        m_cmdList->IASetIndexBuffer(&m_indexBufferView);
        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawIndexedInstanced(kCubeIndexCount, 1, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        m_cmdList->ResourceBarrier(1, &toRenderTarget);

        HR(m_cmdList->Close());
        m_context->EndFrame(slot, m_cmdList.Get());
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_pipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo