#include "ShaderBinding.h"

#include <cmath>
#include <cstring>
#include <stdexcept>

#include "Check.h"
#include "D3D12Context.h"
#include "Log.h"

namespace demo {

namespace {

// 三角形本身没有缩小；是根常量里的 scale 把它缩到不到满屏；颜色：上方紫、右下青蓝、左下粉
constexpr Vertex kVertices[3] = {
    {{0.00f, 0.70f}, {0.85f, 0.55f, 1.00f}},  // 上：淡紫
    {{0.70f, -0.60f}, {0.35f, 0.85f, 1.00f}}, // 右下：青蓝
    {{-0.70f, -0.60f}, {1.00f, 0.45f, 0.70f}},// 左下：粉
};

// 与 HLSL 的 FrameData 完全对应（4 个 float = 16 字节）
struct FrameData {
    float offset[2];
    float scale[2];
};

// 与 HLSL 的 SceneData 对应
struct SceneData {
    float tint[4];
};

// 常量缓冲大小必须是 256 的倍数
constexpr UINT kConstantBufferSize = 256;

// 创建 UPLOAD 堆的缓冲：CPU 可写，GPU 可以直接读。
// 这样省掉了「暂存堆 + CopyBufferRegion」，数据只有几十字节时这是最直接的做法。
void CreateUploadBuffer(ID3D12Device* device, UINT64 size, ID3D12Resource** outResource) {
    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
    heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heapProps.CreationNodeMask = 1;
    heapProps.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    HR(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                       __uuidof(ID3D12Resource),
                                       reinterpret_cast<void**>(outResource)));
}

} // namespace

ShaderBinding::~ShaderBinding() {
    Shutdown();
}

void ShaderBinding::Create(d3d12::Context& context) {
    CreateRootSignature(context);
    CreateBuffers(context);
    CreateDescriptorHeap(context);
    LOG_INFO("[Resource Binding] Root signature + vertex buffer + constant buffer + CBV ready");
}

// ===========================================================================
// 1. 根签名：着色器能看到的资源入口
//    b0 根常量（32 位常量，直接内联在根签名里，更新最快 = Vulkan 的 push constant）
//    b1 描述符表（放一个指向常量缓冲的 CBV = Vulkan 的描述符集）
// ===========================================================================
void ShaderBinding::CreateRootSignature(d3d12::Context& context) {
    // 描述符范围：表里一个 CBV，对应着色器里的寄存器 b1
    D3D12_DESCRIPTOR_RANGE cbvRange{};
    cbvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    cbvRange.NumDescriptors = 1;
    cbvRange.BaseShaderRegister = 1;
    cbvRange.RegisterSpace = 0;
    cbvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[2]{};

    // 参数 0：四个 32 位常量（offset.xy + scale.xy），只对 VS 可见
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    // 参数 1：描述符表，只对 PS 可见
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &cbvRange;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = params;
    desc.NumStaticSamplers = 0;
    desc.pStaticSamplers = nullptr;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    Microsoft::WRL::ComPtr<ID3DBlob> signature;
    Microsoft::WRL::ComPtr<ID3DBlob> error;
    HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
    HR(context.Device()->CreateRootSignature(0, signature->GetBufferPointer(),
                                             signature->GetBufferSize(),
                                             IID_PPV_ARGS(&m_rootSignature)));
}

// ===========================================================================
// 2. 顶点缓冲 + 常量缓冲
// ===========================================================================
void ShaderBinding::CreateBuffers(d3d12::Context& context) {
    ID3D12Device* device = context.Device();

    // 顶点缓冲：创建一次，之后不再修改
    const UINT vbSize = sizeof(kVertices);
    CreateUploadBuffer(device, vbSize, &m_vertexBuffer);
    void* mapped = nullptr;
    HR(m_vertexBuffer->Map(0, nullptr, &mapped));
    std::memcpy(mapped, kVertices, vbSize);
    m_vertexBuffer->Unmap(0, nullptr);

    m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
    m_vertexBufferView.SizeInBytes = vbSize;
    m_vertexBufferView.StrideInBytes = sizeof(Vertex);

    // 常量缓冲：持久映射，每帧直接 memcpy
    CreateUploadBuffer(device, kConstantBufferSize, &m_constantBuffer);
    HR(m_constantBuffer->Map(0, nullptr, &m_constantBufferMapped));
}

// ===========================================================================
// 3. CBV 描述符堆：必须是着色器可见的，否则即使在命令列表里绑了，着色器也读不到
// ===========================================================================
void ShaderBinding::CreateDescriptorHeap(d3d12::Context& context) {
    ID3D12Device* device = context.Device();

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 1;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    heapDesc.NodeMask = 0;
    HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_cbvHeap)));

    D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{};
    cbvDesc.BufferLocation = m_constantBuffer->GetGPUVirtualAddress();
    cbvDesc.SizeInBytes = kConstantBufferSize;
    device->CreateConstantBufferView(&cbvDesc, m_cbvHeap->GetCPUDescriptorHandleForHeapStart());
}

// ===========================================================================
// 4. 逐帧绑定：根常量（b0）-> CBV 描述符表（b1）-> 顶点缓冲
// ===========================================================================
void ShaderBinding::Bind(ID3D12GraphicsCommandList* cmdList, float time) {
    // (1) 根常量：每帧重新计算，让三角形慢慢漂移、缩放像在轻轻呼吸。
    //    只要画面在动，就说明 VS 确实每帧都在读这些常量
    FrameData frame{};
    frame.offset[0] = 0.30f * std::sin(time * 0.9f);
    frame.offset[1] = 0.08f * std::sin(time * 1.7f);
    const float pulse = 0.38f + 0.05f * std::sin(time * 1.3f);
    frame.scale[0] = pulse;
    frame.scale[1] = pulse;
    cmdList->SetGraphicsRoot32BitConstants(0, 4, &frame, 0);

    // (2) 常量缓冲：写入（靠持久映射），然后绑定描述符堆和表
    SceneData scene{};
    scene.tint[0] = 1.0f;
    scene.tint[1] = 1.0f;
    scene.tint[2] = 1.0f;
    scene.tint[3] = 1.0f;
    std::memcpy(m_constantBufferMapped, &scene, sizeof(scene));

    ID3D12DescriptorHeap* heaps[] = {m_cbvHeap.Get()};
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetGraphicsRootDescriptorTable(1, m_cbvHeap->GetGPUDescriptorHandleForHeapStart());

    // (3) 顶点缓冲
    cmdList->IASetVertexBuffers(0, 1, &m_vertexBufferView);
}

void ShaderBinding::Shutdown() {
    m_cbvHeap.Reset();
    if (m_constantBufferMapped && m_constantBuffer) {
        m_constantBuffer->Unmap(0, nullptr);
        m_constantBufferMapped = nullptr;
    }
    m_constantBuffer.Reset();
    m_vertexBuffer.Reset();
    m_rootSignature.Reset();
}

} // namespace demo