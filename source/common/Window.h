// Window: GLFW is only used to open a window and receive input; it creates no graphics context.
// D3D12 needs an HWND, Vulkan needs a VkSurfaceKHR (which GLFW helps create), so this layer is shared by both.
#pragma once

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
// glfwGetWin32Window is only available after defining GLFW_EXPOSE_NATIVE_WIN32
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

    // Creates the window. resizable = false keeps the old fixed-size behaviour (no swap chain
    // recreation needed); the resize_swapchain_rebuild demo passes true to receive native
    // WM_SIZE / WM_EXITSIZEMOVE notifications (see ConsumeResizeRequest).
    void Create(int width, int height, const char* title, bool resizable = false);

    bool ShouldClose() const;  // close button clicked or ESC pressed
    void PollEvents() const;

    GLFWwindow* Native() const { return m_window; }
    HWND        Handle() const { return glfwGetWin32Window(m_window); } // for D3D12

    int Width() const { return m_width; }
    int Height() const { return m_height; }

    // Resize notifications (resizable windows only). The Win32 window procedure installed here
    // tracks WM_SIZE / WM_ENTERSIZEMOVE / WM_EXITSIZEMOVE:
    //   * WM_SIZE while dragging only records the pending size (no swap chain rebuild per pixel);
    //   * WM_SIZE with SIZE_MINIMIZED (0x0) is ignored (swap chain stays valid, minimized);
    //   * WM_EXITSIZEMOVE (end of the drag) commits the pending size, as does a non-drag WM_SIZE
    //     such as maximize/restore.
    // Returns true once per committed resize and writes the new client size in pixels.
    // The caller (DemoRunner -> demo.Resize) is responsible for rebuilding the swap chain.
    bool ConsumeResizeRequest(int& width, int& height);

private:
    static LRESULT CALLBACK SubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void HandleNativeMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void CommitPendingSize();

    GLFWwindow* m_window = nullptr;
    int m_width = 0;
    int m_height = 0;

    // Native resize tracking (only installed for resizable windows).
    WNDPROC m_prevWndProc = nullptr;
    bool m_resizable = false;
    bool m_inSizeMove = false;      // between WM_ENTERSIZEMOVE and WM_EXITSIZEMOVE
    bool m_minimized = false;
    int m_pendingWidth = 0;         // latest WM_SIZE client size during a drag
    int m_pendingHeight = 0;
    int m_resizeRequestWidth = 0;   // committed size waiting for ConsumeResizeRequest
    int m_resizeRequestHeight = 0;
    bool m_hasResizeRequest = false;
};

} // namespace common