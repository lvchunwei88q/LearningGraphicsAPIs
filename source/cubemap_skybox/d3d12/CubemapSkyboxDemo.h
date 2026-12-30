// ---------------------------------------------------------------------------
// [Cubemap Skybox] D3D12 示例 —— 逐帧录制
//
// 每帧往同一个后备缓冲里画两次（先把深度目标清为 1.0）：
//   1. SKY pass —— 全屏三角形（DrawInstanced(3)）使用天空盒 pipeline；像素着色器
//                 用相机射线对 TextureCube 采样；深度测试/写入关闭。
//   2. OBJECT   —— 旋转立方体（depth_test 的旋转：RotateY(t*0.8) * RotateX(t*0.48)，相机在
//                  (2.6, 2.0, 3.4)，Perspective(0.9, aspect, 0.1, 100)），深度 LESS + 写入、
//                  背面剔除；像素着色器把视线向量沿法线反射
//                  并对同一张 cubemap 采样。
//
// 每帧的 root constants（root 参数 0，预留 32 个 DWORD）：
//   sky    : SkyData { right, up, forward, pad } = 64 字节（16 个 DWORD）
//   object : TransformData { mvp, world }        = 128 字节（32 个 DWORD）
// 两个 pipeline 共用根签名（t0 SRV 表 + 每帧绑定一次的静态采样器 s0）。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cmath>
#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "CubemapSkyboxResources.h"

namespace demo {

// 常量块，布局与 Vulkan push constant 结构体及 HLSL cbuffer 完全一致。
struct SkyData {
    float right[4];
    float up[4];
    float forward[4];
    float pad[4];
};
static_assert(sizeof(SkyData) == 64, "SkyData must be 64 bytes (16 DWORDs root constants)");

struct TransformData {
    common::float4x4 mvp;
    common::float4x4 world;
};
static_assert(sizeof(TransformData) == 128, "TransformData must be 128 bytes (32 DWORDs root constants)");

class CubemapSkyboxDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    void Shutdown(d3d12::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

private:
    static void ComputeCameraBasis(SkyData& sky, float aspect) {
        const common::float3 eye{cubemap::kCameraEye[0], cubemap::kCameraEye[1], cubemap::kCameraEye[2]};
        const common::float3 target{cubemap::kCameraTarget[0], cubemap::kCameraTarget[1], cubemap::kCameraTarget[2]};
        const common::float3 up{cubemap::kCameraUp[0], cubemap::kCameraUp[1], cubemap::kCameraUp[2]};
        const common::float3 forward = common::Normalize(target - eye);
        const common::float3 right = common::Normalize(common::Cross(forward, up));
        const common::float3 trueUp = common::Cross(right, forward);
        const float tanHalfFov = std::tan(cubemap::kFovYRadians * 0.5f);
        const common::float3 rightScaled = right * (tanHalfFov * aspect);
        const common::float3 upScaled = trueUp * tanHalfFov;
        sky.right[0] = rightScaled.x; sky.right[1] = rightScaled.y; sky.right[2] = rightScaled.z; sky.right[3] = 0.0f;
        sky.up[0] = upScaled.x; sky.up[1] = upScaled.y; sky.up[2] = upScaled.z; sky.up[3] = 0.0f;
        sky.forward[0] = forward.x; sky.forward[1] = forward.y; sky.forward[2] = forward.z; sky.forward[3] = 0.0f;
        sky.pad[0] = sky.pad[1] = sky.pad[2] = sky.pad[3] = 0.0f;
    }

    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        ID3D12GraphicsCommandList* cmdList = m_resources.BeginRecording(slot);

        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER toRenderTarget{};
        toRenderTarget.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRenderTarget.Transition.pResource = backBuffer;
        toRenderTarget.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_resources.DsvHandle();
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);
        cmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        cmdList->RSSetViewports(1, &viewport);
        cmdList->RSSetScissorRects(1, &scissor);

        cmdList->SetGraphicsRootSignature(m_resources.RootSignature());
        ID3D12DescriptorHeap* heaps[] = {m_resources.SrvHeap()};
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetGraphicsRootDescriptorTable(1, m_resources.SrvTableHandle());
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());

        // ---- Pass 1：天空盒全屏三角形（深度关闭）----
        cmdList->SetPipelineState(m_resources.SkyPipelineState());
        SkyData sky{};
        ComputeCameraBasis(sky, aspect);
        cmdList->SetGraphicsRoot32BitConstants(0, 16, &sky, 0);
        cmdList->DrawInstanced(3, 1, 0, 0);

        // ---- Pass 2：反射立方体（深度 LESS + 写入，剔除 BACK）----
        cmdList->SetPipelineState(m_resources.ObjectPipelineState());
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {cubemap::kCameraEye[0], cubemap::kCameraEye[1], cubemap::kCameraEye[2]},
            {cubemap::kCameraTarget[0], cubemap::kCameraTarget[1], cubemap::kCameraTarget[2]},
            {cubemap::kCameraUp[0], cubemap::kCameraUp[1], cubemap::kCameraUp[2]});
        const common::float4x4 projection = common::Perspective(cubemap::kFovYRadians, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));
        transform.world = world;
        cmdList->SetGraphicsRoot32BitConstants(0, 32, &transform, 0);
        cmdList->IASetVertexBuffers(0, 1, &m_resources.VertexBufferView());
        cmdList->IASetIndexBuffer(&m_resources.IndexBufferView());
        cmdList->DrawIndexedInstanced(CubemapSkyboxResources::kCubeIndexCount, 1, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toRenderTarget);

        HR(cmdList->Close());
        m_context->EndFrame(slot, cmdList);
    }

    d3d12::Context* m_context = nullptr;
    CubemapSkyboxResources m_resources;
};

} // 命名空间 demo