#include "Window.h"

#include <stdexcept>
#include <unordered_map>

#include "Log.h"

namespace common {

namespace {
bool g_glfwInitialized = false;

// 把 HWND 映射到对应的 Window，这样静态的 Win32 子类化窗口过程能把消息转发给实例。
// 放在 .cpp 里，Window.h 就不需要包含 <unordered_map>。
std::unordered_map<HWND, Window*>& WindowRegistry() {
    static std::unordered_map<HWND, Window*> registry;
    return registry;
}
} // namespace

Window::~Window() {
    if (m_window) {
        HWND hwnd = glfwGetWin32Window(m_window);
        if (hwnd) {
            if (m_prevWndProc) {
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(m_prevWndProc));
                m_prevWndProc = nullptr;
            }
            WindowRegistry().erase(hwnd);
        }
        glfwDestroyWindow(m_window);
        m_window = nullptr;
    }
    if (g_glfwInitialized) {
        glfwTerminate();
        g_glfwInitialized = false;
    }
}

void Window::Create(int width, int height, const char* title, bool resizable) {
    if (!g_glfwInitialized) {
        if (!glfwInit()) {
            throw std::runtime_error("glfwInit failed");
        }
        g_glfwInitialized = true;
    }

    // 关键点：不要 OpenGL 上下文。两个后端各用自己的原生 API
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    // 只有 resize_swapchain_rebuild 示例开启可缩放窗口；其他示例保持原来的固定大小窗口
    // （不需要重建交换链）。
    glfwWindowHint(GLFW_RESIZABLE, resizable ? GLFW_TRUE : GLFW_FALSE);
    // 后台模式：verify / 测试运行时绝不能从用户正在使用的窗口抢焦点。以非聚焦状态创建窗口，
    // 并以不激活的方式显示（WM_SIZE 仍会正常送达，所以缩放类 demo 和 --screenshot 不受影响）。
    // 当 GLFW_FOCUS_ON_SHOW=FALSE 时，GLFW 自己就会用 SW_SHOWNA 显示窗口（不激活）。
    // 千万不要在创建之后再加一句 ShowWindow(hwnd, SW_SHOWNOACTIVATE)：对一个已经显示过的窗口
    // 那样再显示一次，会偶发让 Win32 Vulkan surface 报告 currentExtent = 0x0，使交换链陷入
    // 反复 SUBOPTIMAL/OUT_OF_DATE 重建（曾表现为 vulkan_depth_test 的偶发 0xC0000005）。
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
    glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);

    m_window = glfwCreateWindow(width, height, title, nullptr, nullptr);
    if (!m_window) {
        throw std::runtime_error("glfwCreateWindow failed");
    }
    m_width = width;
    m_height = height;
    m_resizable = resizable;

    // ESC 关闭窗口：在按键回调里设置 GLFW 的 should-close 标志，效果和点关闭按钮完全一样。
    // 因此两种关闭路径都会在 PollEvents() 期间被观察到，DemoRunner 才能知道「即将绘制的
    // 这一帧就是最后一帧」（它只在这一帧启用 --screenshot）。如果直接轮询 glfwGetKey，
    // ESC 可能在帧与帧之间改变 ShouldClose()，而此时最后一帧已经画完但没来得及截图。
    glfwSetKeyCallback(m_window, [](GLFWwindow* window, int key, int /*scancode*/, int action,
                                    int /*mods*/) {
        if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS) {
            glfwSetWindowShouldClose(window, GLFW_TRUE);
        }
    });

    if (resizable) {
        // GLFW 会在内部处理 WM_SIZE 以驱动它自己的回调，但 demo 想要的是原生 Win32 的缩放生命周期：
        // 模态拖动循环里的 WM_SIZE，以及用户松开边框时的 WM_EXITSIZEMOVE。这里对 GLFW 的窗口过程
        // 做子类化（处理完再链回原过程），把这些消息归纳成一次提交的缩放请求。
        HWND hwnd = glfwGetWin32Window(m_window);
        WindowRegistry()[hwnd] = this;
        m_prevWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Window::SubclassProc)));
    }

    LOG_INFO("Window created: %dx%d \"%s\" (%s)", width, height, title,
             resizable ? "resizable" : "fixed size");
}

LRESULT CALLBACK Window::SubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto it = WindowRegistry().find(hwnd);
    Window* self = (it != WindowRegistry().end()) ? it->second : nullptr;
    if (self) {
        self->HandleNativeMessage(msg, wParam, lParam);
    }
    if (self && self->m_prevWndProc) {
        return CallWindowProcW(self->m_prevWndProc, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void Window::HandleNativeMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ENTERSIZEMOVE:
        // 用户抓住了边框/标题栏：接下来拖动期间 WM_SIZE 会连续到来。
        // 千万不要每个 WM_SIZE 都重建交换链（那会把拖动卡死）。
        m_inSizeMove = true;
        break;

    case WM_EXITSIZEMOVE:
        // 拖动/缩放结束（或移动了窗口）：现在把最后一次待定尺寸提交一次。
        m_inSizeMove = false;
        CommitPendingSize();
        break;

    case WM_SIZE: {
        const int newWidth = static_cast<int>(LOWORD(lParam));
        const int newHeight = static_cast<int>(HIWORD(lParam));
        if (wParam == SIZE_MINIMIZED) {
            // 最小化：客户区是 0x0。绝不为这个尺寸重建交换链，保留最后一份有效缓冲，
            // 让还原/最小化既便宜又安全。
            m_pendingWidth = 0;
            m_pendingHeight = 0;
            if (!m_minimized) {
                LOG_INFO("[window] WM_SIZE SIZE_MINIMIZED -> keep current swap chain, defer resize");
                m_minimized = true;
            }
            break;
        }
        m_minimized = false;
        // 这里只记住尺寸。交互拖动时由 WM_EXITSIZEMOVE 提交，非拖动变化（最大化、还原、
        // 程序调用的 SetWindowPos）则立即提交。
        m_pendingWidth = newWidth;
        m_pendingHeight = newHeight;
        if (!m_inSizeMove) {
            CommitPendingSize();
        }
        break;
    }

    default:
        break;
    }
}

void Window::CommitPendingSize() {
    if (m_pendingWidth <= 0 || m_pendingHeight <= 0) {
        return; // 最小化或没有有效的待定尺寸：完全跳过重建
    }
    m_resizeRequestWidth = m_pendingWidth;
    m_resizeRequestHeight = m_pendingHeight;
    m_hasResizeRequest = true;
    m_pendingWidth = 0;
    m_pendingHeight = 0;
    m_width = m_resizeRequestWidth;
    m_height = m_resizeRequestHeight;
    LOG_INFO("[window] resize committed: %dx%d -> pending swap chain rebuild", m_width, m_height);
}

bool Window::ConsumeResizeRequest(int& width, int& height) {
    if (!m_hasResizeRequest) {
        return false;
    }
    width = m_resizeRequestWidth;
    height = m_resizeRequestHeight;
    m_hasResizeRequest = false;
    return true;
}

bool Window::ShouldClose() const {
    if (!m_window) {
        return true;
    }
    return glfwWindowShouldClose(m_window) != 0;
}

void Window::PollEvents() const {
    glfwPollEvents();
}

} // namespace common