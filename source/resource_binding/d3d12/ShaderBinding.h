// ---------------------------------------------------------------------------
// 【资源与绑定】D3D12 版
//
// 这个文件只干一件事：把"着色器要用的资源"建出来并绑上去
//   1. 根签名      ID3D12RootSignature      （b0 根常量 + b1 CBV 描述符表）
//   2. 顶点缓冲    ID3D12Resource + VBV
//   3. 常量缓冲    ID3D12Resource + CBV 描述符
//
// main.cpp 只负责 PSO 和主循环，想看"资源怎么绑"就看这里。
// 对应 Vulkan 版：source/resource_binding/vulkan/ShaderBinding.h
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <d3d12.h>

namespace d3d12 {
class Context;
}

namespace demo {

// 顶点格式：位置(float2) + 颜色(float3)，和 HLSL 的 VSInput 一一对应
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

    // 建根签名 + 顶点缓冲 + 常量缓冲 + CBV 描述符堆
    void Create(d3d12::Context& context);
    void Shutdown();

    // PSO 创建时要拿它绑到 desc.pRootSignature 上
    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }

    // 每次 DrawInstanced 之前调用：
    //   ① 推送根常量 b0（每帧变化的 offset/scale，用 time 算）
    //   ② 更新并绑定 CBV 描述符表 b1
    //   ③ 绑定顶点缓冲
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
