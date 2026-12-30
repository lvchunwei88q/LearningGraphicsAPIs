// ---------------------------------------------------------------------------
// [Cubemap Skybox] D3D12 资源 —— 创建与一次性上传
//
// cubemap_skybox 示例的一次性设置：
//   1. 根签名 : b0 root constants（32 个 DWORD = 128 字节，VERTEX），
//               t0 SRV 表（PIXEL），静态采样器 s0（LINEAR + CLAMP，PIXEL）
//   2. 深度目标: D32_FLOAT + DSV（立方体 pass 用；天空盒 pass 忽略深度）
//   3. 几何    : 24 个顶点（pos + normal，24 字节）+ 36 个 uint16 索引
//   4. cubemap : 64x64 RGBA8 Texture2D，DepthOrArraySize = 6，6 个面从
//               UPLOAD 暂存缓冲经 GetCopyableFootprints + CopyTextureRegion 上传，
//               barrier COPY_DEST -> PIXEL_SHADER_RESOURCE，SRV 为
//               D3D12_SRV_DIMENSION_TEXTURECUBE
//   5. 两个 PSO: sky（shaders/cubemap_skybox_sky.hlsl，无顶点输入，剔除 NONE，
//               深度关闭）与 object（shaders/cubemap_skybox.hlsl，POSITION+NORMAL，
//               剔除 BACK，深度 LESS + 写入）
//   6. 命令列表: 一个示例列表，每帧从 BeginRecording(slot) 重置
//
// 新资源概念（cubemap）的 D3D12 <-> Vulkan 对照：
//   Texture2D DepthOrArraySize=6 + SRV TEXTURECUBE  <-> VkImage arrayLayers=6 + CUBE_COMPATIBLE_BIT
//                                                       + VkImageView VK_IMAGE_VIEW_TYPE_CUBE
//   CopyTextureRegion x 6（SubresourceIndex 0..5）    <-> vkCmdCopyBufferToImage，6 个 region
//   静态采样器 CLAMP + LINEAR                       <-> VkSampler addressMode CLAMP_TO_EDGE + LINEAR
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"

#include "../CubemapSkyboxData.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class CubemapSkyboxResources {
public:
    static constexpr UINT kTextureSize = cubemap::kFaceSize;
    static constexpr UINT kFaceCount = cubemap::kFaceCount;
    static constexpr DXGI_FORMAT kTextureFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
    static constexpr UINT kCubeIndexCount = 36;

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateDepthBuffer();
        CreateGeometry();
        CreateCubeMapAndSrv();
        CreatePipelineStates();
        CreateCommandList();
    }

    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_objectPso.Reset();
        m_skyPso.Reset();
        m_rootSignature.Reset();
        m_srvHeap.Reset();
        m_cubeMap.Reset();
        m_vertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_depthBuffer.Reset();
        m_dsvHeap.Reset();
        m_skyVs.clear();
        m_skyPs.clear();
        m_objectVs.clear();
        m_objectPs.clear();
        m_context = nullptr;
    }

    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* SkyPipelineState() const { return m_skyPso.Get(); }
    ID3D12PipelineState* ObjectPipelineState() const { return m_objectPso.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const { return m_dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvTableHandle() const { return m_srvHeap->GetGPUDescriptorHandleForHeapStart(); }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

private:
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

    // 1. 两个 pipeline 共用的根签名：
    //    param 0: b0，32 个 DWORD（128 字节）给物体的 {mvp, world}；天空盒只推 16 个 DWORD。
    //    param 1: t0 描述符表（cubemap TextureCube SRV，PIXEL）。
    //    静态采样器 s0：MIN_MAG_MIP_LINEAR + U/V/W 上 CLAMP（PIXEL）—— cubemap 面内 clamp。
    void CreateRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 32; // 128 字节：float4x4 mvp + float4x4 world
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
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

    // 3. 几何：24 个顶点 x 24 字节（position + normal）+ 36 个 uint16 索引。
    void CreateGeometry() {
        const UINT vbSize = static_cast<UINT>(sizeof(cubemap::kCubeVertices));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, cubemap::kCubeVertices, vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(cubemap::SkyboxVertex); // 24 字节

        const UINT ibSize = static_cast<UINT>(sizeof(cubemap::kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, cubemap::kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;
    }

    // 4. cubemap 纹理：6 个面，每面 64x64 RGBA8，从一个 UPLOAD
    //    暂存缓冲按 6 个子资源上传，然后迁移 COPY_DEST -> PIXEL_SHADER_RESOURCE，并包装为
    //    TextureCube SRV（D3D 面顺序：+X, -X, +Y, -Y, +Z, -Z = 子资源索引 0..5）。
    void CreateCubeMapAndSrv() {
        ID3D12Device* device = m_context->Device();
        std::vector<std::uint8_t> pixels = cubemap::GenerateSkyboxFaces();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC textureDesc{};
        textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        textureDesc.Width = kTextureSize;
        textureDesc.Height = kTextureSize;
        textureDesc.DepthOrArraySize = static_cast<UINT16>(kFaceCount); // 6 个面作为数组切片
        textureDesc.MipLevels = 1;
        textureDesc.Format = kTextureFormat;
        textureDesc.SampleDesc = {1, 0};
        textureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        textureDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_cubeMap)));

        // GetCopyableFootprints 把「逐子资源」的值写进 pNumRows 和 pRowSizeInBytes：
        // 对 6 个面来说，两个指针都必须指向 kFaceCount 个元素的数组（传单个
        // 标量会栈溢出并破坏周围的栈帧）。
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[kFaceCount]{};
        UINT numRows[kFaceCount]{};
        UINT64 rowSizeInBytes[kFaceCount]{};
        UINT64 totalBytes = 0;
        device->GetCopyableFootprints(&textureDesc, 0, kFaceCount, 0, footprints, numRows,
                                      rowSizeInBytes, &totalBytes);

        ComPtr<ID3D12Resource> stagingBuffer;
        CreateUploadBuffer(totalBytes, &stagingBuffer);
        void* mapped = nullptr;
        HR(stagingBuffer->Map(0, nullptr, &mapped));
        const std::size_t faceBytes =
            static_cast<std::size_t>(kTextureSize) * kTextureSize * cubemap::kBytesPerPixel;
        const UINT sourceRowBytes = kTextureSize * cubemap::kBytesPerPixel;
        for (UINT face = 0; face < kFaceCount; ++face) {
            auto* dst = static_cast<std::uint8_t*>(mapped) + footprints[face].Offset;
            const std::uint8_t* src = pixels.data() + face * faceBytes;
            for (UINT y = 0; y < kTextureSize; ++y) {
                std::memcpy(dst + static_cast<std::size_t>(y) * footprints[face].Footprint.RowPitch,
                            src + static_cast<std::size_t>(y) * sourceRowBytes, sourceRowBytes);
            }
        }
        stagingBuffer->Unmap(0, nullptr);

        ComPtr<ID3D12CommandAllocator> uploadAllocator;
        ComPtr<ID3D12GraphicsCommandList> uploadList;
        HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&uploadAllocator)));
        HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, uploadAllocator.Get(), nullptr,
                                     IID_PPV_ARGS(&uploadList)));

        for (UINT face = 0; face < kFaceCount; ++face) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = stagingBuffer.Get();
            source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint = footprints[face];

            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = m_cubeMap.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destination.SubresourceIndex = face;
            uploadList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = m_cubeMap.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        uploadList->ResourceBarrier(1, &barrier);

        HR(uploadList->Close());
        ID3D12CommandList* lists[] = {uploadList.Get()};
        m_context->Queue()->ExecuteCommandLists(1, lists);
        m_context->WaitForGpu();

        D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
        srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeapDesc.NumDescriptors = 1;
        srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)));

        // TextureCube SRV：ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE，6 个数组切片，1 个 mip。
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = kTextureFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.TextureCube.MostDetailedMip = 0;
        srvDesc.TextureCube.MipLevels = 1;
        srvDesc.TextureCube.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_cubeMap.Get(), &srvDesc,
                                         m_srvHeap->GetCPUDescriptorHandleForHeapStart());

        LOG_INFO("[Cubemap] 6 x %ux%u RGBA8 faces uploaded (%llu-byte staging, 6 CopyTextureRegion, "
                 "COPY_DEST -> PIXEL_SHADER_RESOURCE, TEXTURECUBE SRV ready)",
                 kTextureSize, kTextureSize, static_cast<unsigned long long>(totalBytes));
    }

    // 5. 共用根签名的两个 PSO：先 sky（无顶点输入，剔除 NONE，深度关闭），
    //    再 object（POSITION + NORMAL，剔除 BACK，深度 LESS + 写入）。
    void CreatePipelineStates() {
        m_skyVs = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox_sky.vs.cso");
        m_skyPs = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox_sky.ps.cso");
        m_objectVs = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox.vs.cso");
        m_objectPs = common::LoadBinaryFile(SHADER_DIR "/cubemap_skybox.ps.cso");

        // Sky PSO：全屏三角形，无顶点缓冲，不剔除，不进行深度测试/写入。
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_skyVs.data(), m_skyVs.size()};
            desc.PS = {m_skyPs.data(), m_skyPs.size()};
            desc.InputLayout = {nullptr, 0};
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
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

            desc.DepthStencilState.DepthEnable = FALSE;
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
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
            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_skyPso)));
        }

        // Object PSO：POSITION + NORMAL 输入布局，背面剔除，深度 LESS + 写入。
        {
            static const D3D12_INPUT_ELEMENT_DESC inputElements[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };

            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_objectVs.data(), m_objectVs.size()};
            desc.PS = {m_objectPs.data(), m_objectPs.size()};
            desc.InputLayout = {inputElements, 2};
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
            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_objectPso)));
        }

        LOG_INFO("PSO created (cubemap skybox: sky fullscreen pass depth OFF, reflection cube depth LESS + "
                 "back-face culling, TextureCube SRV, LINEAR+CLAMP)");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_skyPso;
    ComPtr<ID3D12PipelineState> m_objectPso;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    ComPtr<ID3D12Resource> m_cubeMap;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;

    std::vector<std::uint8_t> m_skyVs;
    std::vector<std::uint8_t> m_skyPs;
    std::vector<std::uint8_t> m_objectVs;
    std::vector<std::uint8_t> m_objectPs;
};

} // 命名空间 demo