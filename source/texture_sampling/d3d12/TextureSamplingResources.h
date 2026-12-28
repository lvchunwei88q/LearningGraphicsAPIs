// ---------------------------------------------------------------------------
// [Texture Sampling] D3D12 resources — creation and one-time upload
//
// Split from TextureSamplingDemo.h on purpose: this file owns everything that is created once
// in Init() (root signature, depth target, vertex/index buffers, the procedural texture with
// its staging upload + SRV, PSO and command list), while TextureSamplingDemo.h only computes the
// per-frame MVP and records the frame. Keeping the two halves apart stops one file from growing
// into a 400-line wall as each example adds another resource type.
//
// D3D12 <-> Vulkan mapping for the new resource types added by this example:
//   Texture2D (DEFAULT heap, R8G8B8A8_UNORM)        <-> VkImage (VK_FORMAT_R8G8B8A8_UNORM, optimal tiling)
//   UPLOAD staging buffer + CopyTextureRegion       <-> VkBuffer (HOST_VISIBLE) + vkCmdCopyBufferToImage
//   COPY_DEST -> PIXEL_SHADER_RESOURCE barrier      <-> VkImageMemoryBarrier (TRANSFER_DST -> SHADER_READ_ONLY)
//   SRV descriptor (CBV_SRV_UAV heap, D3D12)        <-> VkDescriptorSet binding 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
//   static sampler in the root signature (s0)       <-> VkSampler object at descriptor set 0 binding 1
//   root signature: b0 root constants + t0 table    <-> pipeline layout: push constants + descriptor set 0
//
// UV alignment contract (both backends): UV origin is the top-left texel, v grows downward,
// matching D3D12's default texture coordinate convention. Vulkan's texture upload/mapping must
// compensate for this itself (its convention is v-down when the image rows are uploaded top-first
// and sampled through the same UVs, so copying the vertex UVs verbatim is the expected default;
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
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class TextureSamplingResources {
public:
    // Texture: 64x64 RGBA8, 8x8 cells of 8x8 texels, generated in code (GenerateCheckerPixels).
    static constexpr UINT kTextureWidth = 64;
    static constexpr UINT kTextureHeight = 64;
    static constexpr UINT kCellSize = 8; // 8 texels per cell -> 8x8 cells across the texture
    static constexpr DXGI_FORMAT kTextureFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // same as depth_test
    static constexpr UINT kCubeIndexCount = 36;                        // 6 faces * 2 triangles * 3 indices

    // 24 vertices: 4 unique vertices per face, so every face maps the full 0..1 UV square.
    // (depth_test could share 8 corners because it only needed a position-dependent color; a texture
    // needs a separate UV per face corner, otherwise side/top faces would stretch one projection.)
    // Each face lists BL, BR, TR, TL as seen from OUTSIDE the cube, winding CCW in the right-handed
    // coordinate system (cross(BR-BL, TR-BL) points along the outward normal). UVs use the top-left
    // origin / v-down contract: BL=(0,1), BR=(1,1), TR=(1,0), TL=(0,0).
    static constexpr common::VertexPT kCubeVertices[24] = {
        // +Z face (outward +Z, screen right = +X, screen up = +Y)
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -Z face (outward -Z, screen right = -X, screen up = +Y)
        {{ 1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +X face (outward +X, screen right = -Z, screen up = +Y)
        {{ 1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -X face (outward -X, screen right = +Z, screen up = +Y)
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +Y face (outward +Y, screen right = +X, screen up = -Z)
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // -Y face (outward -Y, screen right = +X, screen up = +Z)
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 0.0f}},
    };

    // Two triangles per face: (BL, BR, TR) and (BL, TR, TL), CCW from outside like depth_test.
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

    // Resets the demo command list for this frame slot. Pipeline state and root signature are not
    // inherited by a reset command list, so TextureSamplingDemo.h sets both while recording.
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
    // =======================================================================
    // Procedural 64x64 RGBA8 texture: 8x8 cells, 8x8 texels each.
    // Why procedural: the repository keeps no binary image assets, both backends can generate
    // bit-identical texels from the same ~10 lines of code, and the pattern is chosen so a
    // screenshot exposes common bugs immediately:
    //   * checker alternation (bright blue vs dim blue) exposes blurry / wrong filtering;
    //   * red increases with u (left -> right), green increases with v (top -> bottom), so a
    //     flipped V or mirrored U is obvious from the corner colors;
    //   * four distinct corner cells act as orientation markers:
    //       (0,0)=white (top-left), (7,0)=red (top-right), (0,7)=green (bottom-left), (7,7)=black.
    // =======================================================================
    static void GenerateCheckerPixels(std::uint8_t* pixels) {
        constexpr UINT cells = kTextureWidth / kCellSize; // 8
        for (UINT y = 0; y < kTextureHeight; ++y) {
            for (UINT x = 0; x < kTextureWidth; ++x) {
                const UINT cx = x / kCellSize; // column 0..7, left -> right (u)
                const UINT cy = y / kCellSize; // row 0..7, top -> bottom (v)
                std::uint8_t r = 0, g = 0, b = 0;
                if (cx == 0 && cy == 0) {
                    r = 255; g = 255; b = 255; // top-left marker: white
                } else if (cx == cells - 1 && cy == 0) {
                    r = 255; g = 32; b = 32; // top-right marker: red
                } else if (cx == 0 && cy == cells - 1) {
                    r = 32; g = 255; b = 32; // bottom-left marker: green
                } else if (cx == cells - 1 && cy == cells - 1) {
                    r = 0; g = 0; b = 0; // bottom-right marker: black
                } else {
                    // R rises along u, G rises along v; B alternates like a checkerboard.
                    const bool bright = ((cx + cy) & 1u) == 0;
                    r = static_cast<std::uint8_t>(40 + (180 * cx) / (cells - 1));
                    g = static_cast<std::uint8_t>(40 + (180 * cy) / (cells - 1));
                    b = bright ? 240 : 60;
                }
                const std::size_t offset = (static_cast<std::size_t>(y) * kTextureWidth + x) * 4;
                pixels[offset + 0] = r;
                pixels[offset + 1] = g;
                pixels[offset + 2] = b;
                pixels[offset + 3] = 255; // opaque alpha (the PS also forces alpha to 1)
            }
        }
    }

    // UPLOAD-heap buffer: CPU writes it, GPU reads it directly. Fine for tiny static geometry or
    // staging data (not for large per-frame dynamic buffers, where DEFAULT + copy is cheaper).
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
    // 1. Root signature: b0 root constants (mvp) + t0 SRV table + static sampler s0.
    //    - b0 root constants <-> Vulkan push constants (same as depth_test).
    //    - t0 descriptor table <-> Vulkan descriptor set 0 binding 0 (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).
    //    - s0 static sampler <-> Vulkan VkSampler at descriptor set 0 binding 1. D3D12 bakes static
    //      samplers into the root signature (no sampler heap, no bind call); Vulkan needs a sampler
    //      object written into a descriptor. LINEAR + WRAP on both sides.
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

        // Static sampler: LINEAR min/mag/mip (smooth cell borders on a magnified 64x64 texture) and
        // WRAP addressing (repeat outside [0,1]); no mip levels exist, so the mip filter is irrelevant
        // but still set for a complete, valid descriptor.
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
    // 2. Depth target + DSV (same setup as depth_test; see that file for the barrier discussion).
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
    // 3. Vertex + index buffer (24 vertices x 20 bytes, 36 uint16 indices)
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
    // 4. Texture creation + upload + SRV
    //    DEFAULT heap is not CPU-writable, so the pixels go through a temporary UPLOAD-heap
    //    staging buffer with CopyTextureRegion (one row per footprint row, respecting RowPitch
    //    padding), followed by a barrier COPY_DEST -> PIXEL_SHADER_RESOURCE so the PS can sample it.
    //    The upload is recorded on a temporary command list and the GPU is waited for once; after
    //    that the staging buffer is no longer needed and is released.
    // =======================================================================
    void CreateTextureAndSrv() {
        ID3D12Device* device = m_context->Device();

        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kTextureWidth) * kTextureHeight * 4);
        GenerateCheckerPixels(pixels.data());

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

        // A DEFAULT-heap texture cannot be written by the CPU; COPY_DEST is the required initial state.
        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_texture)));

        // Copyable footprint: D3D12 pads every row to 256 bytes (64 * 4 = 256 here, already aligned),
        // so always lay out the staging buffer with the returned footprint.RowPitch instead of assuming.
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

        // Temporary command list/allocator just for the upload; released once WaitForGpu() returns.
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

        // The PS will read the texture: switch from copy destination to shader resource.
        // (Vulkan equivalent: VkImageMemoryBarrier TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL.)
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

        // SRV descriptor heap: must be SHADER_VISIBLE so the GPU can read the descriptor.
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
    // 5. PSO: VertexPT input layout, same depth/culling state as depth_test, s0 sampler is static
    // =======================================================================
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // POSITION (R32G32B32_FLOAT, offset 0) + TEXCOORD (R32G32_FLOAT, offset 12) from Vertex.h
        desc.InputLayout = common::VertexPTInputLayout();
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // Same culling convention as depth_test: indices are CCW from outside, so CCW = front.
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

        // Blending stays disabled: opaque cube, every field still needs a valid enum value.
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

        // Depth test ON, depth write ON, LESS comparison (same as depth_test).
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