// D3D12 compute_shader 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；本示例代码与本文件同级：
//   ComputeShaderResources.h — 一次性设置（compute/present 根签名 + PSO、带 u0/t0 视图的 UAV 纹理）
//   ComputeShaderDemo.h      — 逐帧录制：Dispatch(160,90,1) plasma -> 屏障 -> 全屏 present
#include "ComputeShaderDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ComputeShaderDemo>(argc, argv, "D3D12 Compute Shader");
}