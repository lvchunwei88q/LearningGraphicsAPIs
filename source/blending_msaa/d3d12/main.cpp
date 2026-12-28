// D3D12 blending_msaa 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；示例代码与本文件同级：
//   BlendingMsaaResources.h — 一次性设置：根签名、4x MSAA 颜色/深度目标 + TEXTURE2DMS
//                             视图、立方体/四边形缓冲、不透明 + 透明 PSO（一对着色器）
//   BlendingMsaaDemo.h      — 逐帧录制：不透明立方体 -> 透明四边形远->近 ->
//                             ResolveSubresource 到后台缓冲，带显式屏障
#include "BlendingMsaaDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::BlendingMsaaDemo>(argc, argv, "D3D12 Blending and MSAA");
}