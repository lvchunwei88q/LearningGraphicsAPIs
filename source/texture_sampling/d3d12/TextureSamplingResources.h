// ---------------------------------------------------------------------------
// [纹理采样] D3D12 资源 —— 创建与一次性上传
//
// 故意从 TextureSamplingDemo.h 拆出：本文件负责 Init() 中只创建一次的内容
// （根签名、深度目标、顶点/索引缓冲、带 staging 上传与 SRV 的程序纹理、PSO 和命令列表），
// TextureSamplingDemo.h 只计算逐帧 MVP 并录制帧。把两部分分开可以避免每增加一种
// 资源类型就把单个文件堆成 400 行的墙。
//
// 本示例新增资源类型的 D3D12 <-> Vulkan 对应关系：
//   Texture2D（DEFAULT 堆，R8G8B8A8_UNORM）      <-> VkImage（VK_FORMAT_R8G8B8A8_UNORM，optimal tiling）
//   UPLOAD staging 缓冲 + CopyTextureRegion      <-> VkBuffer（HOST_VISIBLE）+ vkCmdCopyBufferToImage
//   COPY_DEST -> PIXEL_SHADER_RESOURCE barrier    <-> VkImageMemoryBarrier（TRANSFER_DST -> SHADER_READ_ONLY）
//   SRV 描述符（CBV_SRV_UAV 堆，D3D12）           <-> VkDescriptorSet binding 0，VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
//   根签名中的静态采样器（s0）                    <-> descriptor set 0 binding 1 的 VkSampler 对象
//   根签名：b0 根常量 + t0 描述符表               <-> 管线布局：push constants + descriptor set 0
//
// UV 对齐契约（两个后端一致）：UV 原点在左上角纹素，v 向下增长，
// 与 D3D12 的默认纹理坐标约定一致。Vulkan 的纹理上传/映射必须自行处理该约定
// （按从上到下顺序上传图像行，并用相同 UV 采样时，Vulkan 的 v 也是向下的，
// 因此逐字复制顶点 UV 就是预期的默认做法；Vulkan 孪生实现会在自身注释中说明采用了哪种转换）。
// ---------------------------------------------------------------------------
// the Vulkan twin documents whichever conversion it uses).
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
#include "DemoAssets.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class TextureSamplingResources {
public:
    // 纹理：64x64 RGBA8，8x8 个单元格、每格 8x8 纹素，由代码生成
    // （common/DemoAssets.h 中的 common::GenerateCheckerTexture）。
    static constexpr UINT kTextureWidth = 64;
    static constexpr UINT kTextureHeight = 64;
    static constexpr DXGI_FORMAT kTextureFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // same as depth_test
    static constexpr UINT kCubeIndexCount = 36;                        // 6 faces * 2 triangles * 3 indices

    // 24 个顶点：每个面 4 个独立顶点，使每个面完整映射 0..1 的 UV 方块。
    // （depth_test 可以共享 8 个角点，因为它只需要依赖位置的颜色；而纹理
    // 需要每个面角有独立的 UV，否则侧面/顶面会拉伸同一个投影。）
    // 每个面从立方体外部看按 BL、BR、TR、TL 排列，在右手坐标系中为 CCW
    // （cross(BR-BL, TR-BL) 指向外法线）。UV 采用左上角原点 / v 向下契约：
    // BL=(0,1)，BR=(1,1)，TR=(1,0)，TL=(0,0)。
    static constexpr common::VertexPT kCubeVertices[24] = {
        // +Z 面（外法线 +Z，屏幕右 = +X，屏幕上 = +Y）
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -Z 面（外法线 -Z，屏幕右 = -X，屏幕上 = +Y）
        {{ 1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +X 面（外法线 +X，屏幕右 = -Z，屏幕上 = +Y）
        {{ 1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -X 面（外法线 -X，屏幕右 = +Z，屏幕上 = +Y）
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +Y 面（外法线 +Y，屏幕右 = +X，屏幕上 = -Z）
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // -Y 面（外法线 -Y，屏幕右 = +X，屏幕上 = +Z）
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 0.0f}},
    };

    // 每个面两个三角形：(BL, BR, TR) 和 (BL, TR, TL)，与 depth_test 一样从外侧看为 CCW。
    static constexpr std::uint16_t kCubeIndices[36] = {
         0,  1,  2,  0,  2,  3, // +Z
         4,  5,  6,  4,  6,  7, // -Z
         8,  9, 10,  8, 10, 11, // +X
        12, 13, 14, 12, 14, 15, // -X
        16, 17, 18, 16, 18, 19, // +Y
        20, 21, 22, 20, 22, 23, // -Y
    };

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateDepthBuffer();
        CreateGeometry();
        CreateTextureAndSrv();
        CreatePipelineState();
        CreateCommandList();
    }

    // 为当前帧槽重置 demo 命令列表。重置后的命令列表不会继承管线状态和根签名，
    // 因此 TextureSamplingDemo.h 在录制时会重新设置两者。
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_rootSignature.Reset();
        m_srvHeap.Reset();
        m_texture.Reset();
        m_vertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_depthBuffer.Reset();
        m_dsvHeap.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_context = nullptr;
    }

    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* PipelineState() const { return m_pipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const { return m_dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvTableHandle() const { return m_srvHeap->GetGPUDescriptorHandleForHeapStart(); }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

private:
    // 程序化 64x64 RGBA8 棋盘格生成器现在位于 common/DemoAssets.h
    // （common::GenerateCheckerTexture），供 D3D12 与 Vulkan 示例共享同一份实现。

    // UPLOAD 堆缓冲：CPU 写入，GPU 直接读取。适合很小的静态几何或 staging 数据
    // （不适合大的逐帧动态缓冲，那种情况 DEFAULT + copy 更省）。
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
    // 1. 根签名：b0 根常量（mvp）+ t0 SRV 描述符表 + 静态采样器 s0。
    //    - b0 根常量 <-> Vulkan push constants（同 depth_test）。
    //    - t0 描述符表 <-> Vulkan descriptor set 0 binding 0（VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE）。
    //    - s0 静态采样器 <-> Vulkan VkSampler（descriptor set 0 binding 1）。D3D12 把静态采样器
    //      烘焙进根签名（不需要采样器堆，也没有绑定调用）；Vulkan 则需要把采样器对象
    //      写入描述符。两侧都是 LINEAR + WRAP。
    // =======================================================================
    void CreateRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0; // register(t0) in texture_sampling.hlsl
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0; // register(b0) Transform.mvp
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 16; // 64 bytes = float4x4
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; // only the PS samples gTexture

        // 静态采样器：LINEAR min/mag/mip（放大 64x64 纹理时单元边界平滑）与
        // WRAP 寻址（超出 [0,1] 时重复）；当前没有 mip 层级，mip 过滤无关紧要，
        // 但仍设置为完整合法的描述符。
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0; // register(s0)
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
    // 2. 深度目标 + DSV（与 depth_test 相同；barrier 讨论见该文件）。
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
    // 3. 顶点 + 索引缓冲（24 个顶点 x 20 字节，36 个 uint16 索引）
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
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPT); // 20 bytes: float3 pos + float2 uv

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
    // 4. 纹理创建 + 上传 + SRV
    //    DEFAULT 堆 CPU 不可写，因此像素先进入临时 UPLOAD 堆 staging 缓冲，
    //    再用 CopyTextureRegion 拷贝（每个 footprint 行一行，遵守 RowPitch 对齐），
    //    随后用 COPY_DEST -> PIXEL_SHADER_RESOURCE barrier 使 PS 可以采样。
    //    上传记录在临时命令列表上并等待 GPU 一次；之后 staging 缓冲不再需要，会被释放。
    // =======================================================================
    // =======================================================================
    void CreateTextureAndSrv() {
        ID3D12Device* device = m_context->Device();

        std::vector<std::uint8_t> pixels = common::GenerateCheckerTexture(kTextureWidth, kTextureHeight);

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC textureDesc{};
        textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        textureDesc.Width = kTextureWidth;
        textureDesc.Height = kTextureHeight;
        textureDesc.DepthOrArraySize = 1;
        textureDesc.MipLevels = 1;
        textureDesc.Format = kTextureFormat;
        textureDesc.SampleDesc = {1, 0};
        textureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        textureDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        // DEFAULT 堆纹理无法由 CPU 写入；COPY_DEST 是必需的初始状态。
        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_texture)));

        // 可拷贝 footprint：D3D12 每行补齐到 256 字节（这里 64 * 4 = 256，已对齐），
        // 因此必须始终按返回的 footprint.RowPitch 排布 staging 缓冲，不要凭空假设。
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT numRows = 0;
        UINT64 rowSizeInBytes = 0;
        UINT64 totalBytes = 0;
        device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, &numRows, &rowSizeInBytes,
                                      &totalBytes);

        ComPtr<ID3D12Resource> stagingBuffer;
        CreateUploadBuffer(totalBytes, &stagingBuffer);
        void* mapped = nullptr;
        HR(stagingBuffer->Map(0, nullptr, &mapped));
        const UINT sourceRowBytes = kTextureWidth * 4;
        for (UINT y = 0; y < kTextureHeight; ++y) {
            std::memcpy(static_cast<std::uint8_t*>(mapped) +
                            static_cast<std::size_t>(y) * footprint.Footprint.RowPitch,
                        pixels.data() + static_cast<std::size_t>(y) * sourceRowBytes, sourceRowBytes);
        }
        stagingBuffer->Unmap(0, nullptr);

        // 仅用于上传的临时命令列表/分配器；WaitForGpu() 返回后即释放。
        ComPtr<ID3D12CommandAllocator> uploadAllocator;
        ComPtr<ID3D12GraphicsCommandList> uploadList;
        HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&uploadAllocator)));
        HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, uploadAllocator.Get(), nullptr,
                                     IID_PPV_ARGS(&uploadList)));

        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = stagingBuffer.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = footprint;

        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = m_texture.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;

        uploadList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);

        // PS 将读取纹理：从拷贝目标切换到着色器资源。
        // （Vulkan 对应：VkImageMemoryBarrier TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL。）
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = m_texture.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        uploadList->ResourceBarrier(1, &barrier);

        HR(uploadList->Close());
        ID3D12CommandList* lists[] = {uploadList.Get()};
        m_context->Queue()->ExecuteCommandLists(1, lists);
        m_context->WaitForGpu(); // upload finished -> staging buffer and temp objects are safe to release

        // SRV 描述符堆：必须带 SHADER_VISIBLE，GPU 才能读取描述符。
        D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
        srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeapDesc.NumDescriptors = 1;
        srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)));

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = kTextureFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_texture.Get(), &srvDesc,
                                         m_srvHeap->GetCPUDescriptorHandleForHeapStart());

        LOG_INFO("[Texture] %ux%u RGBA8 procedural texture uploaded (%llu-byte staging, RowPitch %u, COPY_DEST -> PIXEL_SHADER_RESOURCE, SRV ready)",
                 kTextureWidth, kTextureHeight, static_cast<unsigned long long>(totalBytes),
                 footprint.Footprint.RowPitch);
    }

    // =======================================================================
    // 5. PSO：VertexPT 输入布局，深度/剔除状态与 depth_test 相同，s0 采样器为静态
    // =======================================================================
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // 来自 Vertex.h 的 POSITION（R32G32B32_FLOAT，偏移 0）+ TEXCOORD（R32G32_FLOAT，偏移 12）
        desc.InputLayout = common::VertexPTInputLayout();
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // 剔除约定与 depth_test 相同：索引从外部看为 CCW，因此 CCW 为正面。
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

        // 混合保持关闭：不透明立方体，每个字段仍需合法枚举值。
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

        // 开启深度测试、开启深度写入、LESS 比较（同 depth_test）。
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
        LOG_INFO("PSO created (texture sampling: LINEAR+WRAP static sampler, D32_FLOAT depth, back-face culling)");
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
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    ComPtr<ID3D12Resource> m_texture;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo