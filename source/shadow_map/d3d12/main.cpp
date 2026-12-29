// D3D12 shadow_map 入口点。
// 公共骨架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）位于
// common/DemoRunner.h；本示例的代码在同目录下：
//   ShadowMapResources.h —— 一次性创建（root signature、1024x1024 D32 阴影贴图、场景
//                          深度缓冲、场景几何、阴影 PSO + 主 PSO）
//   ShadowMapDemo.h      —— 每帧录制：从光源渲染阴影 pass，再渲染主 pass
//                          用 3x3 PCF 采样阴影贴图
#include "ShadowMapDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ShadowMapDemo>(argc, argv, "D3D12 Shadow Map");
}