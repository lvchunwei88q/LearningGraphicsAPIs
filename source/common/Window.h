// Window：GLFW 只用来开窗口和接收输入，不创建任何图形上下文。
// D3D12 需要 HWND，Vulkan 需要 VkSurfaceKHR（由 GLFW 帮忙创建），所以这一层两端共用。
#pragma once

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
// 只有定义了 GLFW_EXPOSE_NATIVE_WIN32 之后才能用 glfwGetWin32Window
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include <windows.h>

namespace common {

class Window {
public:
    Window() = default;
    ~Window();

    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    // 创建窗口。resizable = false 保持旧的固定大小行为（不需要重建交换链）；
    // resize_swapchain_rebuild 示例传 true，以接收原生的 WM_SIZE / WM_EXITSIZEMOVE
    // 通知（见 ConsumeResizeRequest）。
    void Create(int width, int height, const char* title, bool resizable = false);

    bool ShouldClose() const;  // 点了关闭按钮或按了 ESC
    void PollEvents() const;

    GLFWwindow* Native() const { return m_window; }
    HWND        Handle() const { return glfwGetWin32Window(m_window); } // 给 D3D12 用

    int Width() const { return m_width; }
    int Height() const { return m_height; }

    // 缩放通知（仅可缩放窗口）。这里安装的 Win32 窗口过程会跟踪
    // WM_SIZE / WM_ENTERSIZEMOVE / WM_EXITSIZEMOVE：
    //   * 拖动过程中的 WM_SIZE 只记录待定尺寸（不会每个像素都重建一次交换链）；
    //   * 带 SIZE_MINIMIZED（0x0）的 WM_SIZE 直接忽略（交换链保持有效，窗口最小化）；
    //   * WM_EXITSIZEMOVE（拖动结束）提交待定尺寸，非拖动的 WM_SIZE（比如最大化/还原）也会提交。
    // 每次提交的缩放返回一次 true，并把新的客户区尺寸（像素）写进输出参数。
    // 之后由调用方（DemoRunner -> demo.Resize）负责重建交换链。
    bool ConsumeResizeRequest(int& width, int& height);

private:
    static LRESULT CALLBACK SubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void HandleNativeMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void CommitPendingSize();

    GLFWwindow* m_window = nullptr;
    int m_width = 0;
    int m_height = 0;

    // 原生缩放跟踪（只为可缩放窗口安装）。
    WNDPROC m_prevWndProc = nullptr;
    bool m_resizable = false;
    bool m_inSizeMove = false;      // 处于 WM_ENTERSIZEMOVE 与 WM_EXITSIZEMOVE 之间
    bool m_minimized = false;
    int m_pendingWidth = 0;         // 拖动过程中最新的 WM_SIZE 客户区宽度
    int m_pendingHeight = 0;
    int m_resizeRequestWidth = 0;   // 已提交、等待 ConsumeResizeRequest 取走的尺寸
    int m_resizeRequestHeight = 0;
    bool m_hasResizeRequest = false;
};

} // namespace common