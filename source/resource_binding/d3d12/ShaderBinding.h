// ---------------------------------------------------------------------------
// [Resources and Binding] D3D12 version
//
// This file does one thing: create the resources the shaders need and bind them
//   1. Root signature   ID3D12RootSignature      (b0 root constants + b1 CBV descriptor table)
//   2. Vertex buffer    ID3D12Resource + VBV
//   3. Constant buffer  ID3D12Resource + CBV descriptor
//
// main.cpp only handles the PSO and the main loop; look here to see how resources are bound.
// Vulkan counterpart: source/resource_binding/vulkan/ShaderBinding.h
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <d3d12.h>

namespace d3d12 {
class Context;
}

namespace demo {

// Vertex format: position (float2) + color (float3), matching HLSL's VSInput one-to-one
struct Vertex {
    float position[2];
    float color[3];
};

class ShaderBinding {
public:
    ShaderBinding() = default;
    ~ShaderBinding();

    ShaderBinding(const ShaderBinding&) = delete;
    ShaderBinding& operator=(const ShaderBinding&) = delete;

    // Create the root signature + vertex buffer + constant buffer + CBV descriptor heap
    void Create(d3d12::Context& context);
    void Shutdown();

    // Used as desc.pRootSignature when creating the PSO
    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }

    // Call before every DrawInstanced:
    //   (1) Push root constants b0 (per-frame offset/scale computed from time)
    //   (2) Update and bind the CBV descriptor table b1
    //   (3) Bind the vertex buffer
    void Bind(ID3D12GraphicsCommandList* cmdList, float time);

private:
    void CreateRootSignature(d3d12::Context& context);
    void CreateBuffers(d3d12::Context& context);
    void CreateDescriptorHeap(d3d12::Context& context);

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};

    Microsoft::WRL::ComPtr<ID3D12Resource> m_constantBuffer;
    void* m_constantBufferMapped = nullptr;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_cbvHeap;
};

} // namespace demo
