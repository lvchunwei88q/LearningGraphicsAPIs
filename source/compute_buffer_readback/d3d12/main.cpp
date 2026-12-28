// D3D12 compute_buffer_readback 入口。
// 共享脚手架（命令行、窗口、context、帧循环、--screenshot/--self-test）位于
// common/DemoRunner.h；本示例的代码与文件同目录：
//   ComputeBufferReadbackResources.h —— 缓冲（UPLOAD 输入 / DEFAULT UAV 输出 / READBACK 结果）、
//                                      描述符堆、root signature、PSO、一次性计算 + 拷贝
//                                      + fence + Map + 对 CPU 参考的数值验证
//   ComputeBufferReadbackDemo.h      —— 第一帧运行一次验证，然后把已验证的输出缓冲
//                                      呈现为 32x32 色块。
#include "ComputeBufferReadbackDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ComputeBufferReadbackDemo>(
        argc, argv, "D3D12 Compute Buffer Readback");
}