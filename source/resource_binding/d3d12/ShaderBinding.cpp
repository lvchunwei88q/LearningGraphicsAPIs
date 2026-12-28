#include "ShaderBinding.h"

#include <cmath>
#include <cstring>
#include <stdexcept>

#include "Check.h"
#include "D3D12Context.h"
#include "Log.h"

namespace demo {

namespace {

// The triangle itself is not shrunk; the scale in the root constants shrinks it to less than full screen; colors: purple top, cyan-blue right, pink left
constexpr Vertex kVertices[3] = {
    {{0.00f, 0.70f}, {0.85f, 0.55f, 1.00f}},  // top: light purple
    {{0.70f, -0.60f}, {0.35f, 0.85f, 1.00f}}, // bottom right: cyan-blue
    {{-0.70f, -0.60f}, {1.00f, 0.45f, 0.70f}},// bottom left: pink
};

// Matches HLSL's FrameData exactly (4 floats = 16 bytes)
struct FrameData {
    float offset[2];
    float scale[2];
};

// Matches HLSL's SceneData
struct SceneData {
    float tint[4];
};

// Constant buffer size must be a multiple of 256
constexpr UINT kConstantBufferSize = 256;

// Create an UPLOAD-heap buffer: CPU-writable and directly readable by the GPU.
// This skips "staging heap + CopyBufferRegion", which is the most direct approach when the data is only a few dozen bytes.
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
// 1. Root signature: the resource entry points visible to the shaders
//    b0 root constants (32-bit constants inlined into the root signature, fastest to update = Vulkan's push constant)
//    b1 descriptor table (holds one CBV pointing to the constant buffer = Vulkan's descriptor set)
// ===========================================================================
void ShaderBinding::CreateRootSignature(d3d12::Context& context) {
    // Descriptor range: one CBV in the table, matching register b1 in the shader
    D3D12_DESCRIPTOR_RANGE cbvRange{};
    cbvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    cbvRange.NumDescriptors = 1;
    cbvRange.BaseShaderRegister = 1;
    cbvRange.RegisterSpace = 0;
    cbvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[2]{};

    // Parameter 0: four 32-bit constants (offset.xy + scale.xy), visible to the VS only
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    // Parameter 1: descriptor table, visible to the PS only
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
// 2. Vertex buffer + constant buffer
// ===========================================================================
void ShaderBinding::CreateBuffers(d3d12::Context& context) {
    ID3D12Device* device = context.Device();

    // Vertex buffer: created once and never modified
    const UINT vbSize = sizeof(kVertices);
    CreateUploadBuffer(device, vbSize, &m_vertexBuffer);
    void* mapped = nullptr;
    HR(m_vertexBuffer->Map(0, nullptr, &mapped));
    std::memcpy(mapped, kVertices, vbSize);
    m_vertexBuffer->Unmap(0, nullptr);

    m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
    m_vertexBufferView.SizeInBytes = vbSize;
    m_vertexBufferView.StrideInBytes = sizeof(Vertex);

    // Constant buffer: persistently mapped, memcpy'd directly every frame
    CreateUploadBuffer(device, kConstantBufferSize, &m_constantBuffer);
    HR(m_constantBuffer->Map(0, nullptr, &m_constantBufferMapped));
}

// ===========================================================================
// 3. CBV descriptor heap: must be shader-visible, otherwise the shader cannot read it even if bound in the command list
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
// 4. Per-frame binding: root constants (b0) -> CBV descriptor table (b1) -> vertex buffer
// ===========================================================================
void ShaderBinding::Bind(ID3D12GraphicsCommandList* cmdList, float time) {
    // (1) Root constants: recomputed every frame so the triangle drifts slowly and gently breathes in scale.
    //    If the image moves, the VS is truly reading these constants every frame
    FrameData frame{};
    frame.offset[0] = 0.30f * std::sin(time * 0.9f);
    frame.offset[1] = 0.08f * std::sin(time * 1.7f);
    const float pulse = 0.38f + 0.05f * std::sin(time * 1.3f);
    frame.scale[0] = pulse;
    frame.scale[1] = pulse;
    cmdList->SetGraphicsRoot32BitConstants(0, 4, &frame, 0);

    // (2) Constant buffer: write to it (persistent mapping), then bind the descriptor heap and table
    SceneData scene{};
    scene.tint[0] = 1.0f;
    scene.tint[1] = 1.0f;
    scene.tint[2] = 1.0f;
    scene.tint[3] = 1.0f;
    std::memcpy(m_constantBufferMapped, &scene, sizeof(scene));

    ID3D12DescriptorHeap* heaps[] = {m_cbvHeap.Get()};
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetGraphicsRootDescriptorTable(1, m_cbvHeap->GetGPUDescriptorHandleForHeapStart());

    // (3) Vertex buffer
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
