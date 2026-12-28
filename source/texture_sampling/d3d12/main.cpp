// D3D12 texture_sampling 入口点。
// 公共骨架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；示例代码位于同目录：
//   TextureSamplingResources.h —— 一次性创建（根签名、PSO、缓冲、纹理上传、SRV）
//   TextureSamplingDemo.h      —— 逐帧 MVP 更新与命令录制
#include "TextureSamplingDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::TextureSamplingDemo>(argc, argv, "D3D12 Texture Sampling");
}