#include "Window.h"

#include <stdexcept>
#include <unordered_map>

#include "Log.h"

namespace common {

namespace {
bool g_glfwInitialized = false;

// Maps an HWND to its Window so the static Win32 subclass proc can forward messages to the
// instance. Kept in the .cpp so Window.h does not need <unordered_map>.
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

    // Key point: no OpenGL context. Both backends use their own native API
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    // Only the resize_swapchain_rebuild demo opts into a resizable window; every other example
    // keeps the old fixed-size window (no swap chain recreation needed).
    glfwWindowHint(GLFW_RESIZABLE, resizable ? GLFW_TRUE : GLFW_FALSE);
    // Background mode: verify / test runs must never steal focus from the window the user is
    // working in. Create the window unfocused and show it without activating it (WM_SIZE is
    // still delivered normally, so resize demos and --screenshot are unaffected).
    // With GLFW_FOCUS_ON_SHOW=FALSE, GLFW itself shows the window with SW_SHOWNA (no
    // activation). Do NOT add an extra ShowWindow(hwnd, SW_SHOWNOACTIVATE) after creation:
    // re-showing an already shown window that way intermittently makes the Win32 Vulkan
    // surface report currentExtent = 0x0, which sends the swap chain into repeated
    // SUBOPTIMAL/OUT_OF_DATE rebuilds (seen as a rare 0xC0000005 in vulkan_depth_test).
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
    glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);

    m_window = glfwCreateWindow(width, height, title, nullptr, nullptr);
    if (!m_window) {
        throw std::runtime_error("glfwCreateWindow failed");
    }
    m_width = width;
    m_height = height;
    m_resizable = resizable;

    // ESC closes the window, exactly like the close button, by setting GLFW's should-close flag
    // inside the key callback. Both close paths are therefore observed during PollEvents(), which
    // lets DemoRunner tell that the frame about to be drawn is the last one (it arms --screenshot
    // on that frame only). Polling glfwGetKey directly would let ESC flip ShouldClose() between
    // frames, after the last frame had already been drawn without capture.
    glfwSetKeyCallback(m_window, [](GLFWwindow* window, int key, int /*scancode*/, int action,
                                    int /*mods*/) {
        if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS) {
            glfwSetWindowShouldClose(window, GLFW_TRUE);
        }
    });

    if (resizable) {
        // GLFW handles WM_SIZE internally for its own callbacks, but the demo wants the raw Win32
        // resize lifecycle: WM_SIZE during the modal drag loop and WM_EXITSIZEMOVE when the user
        // releases the border. Subclass the GLFW window procedure (chain to the original one) and
        // translate those messages into one committed resize request.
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
        // The user grabbed the border/title bar: WM_SIZE will now arrive continuously while
        // dragging. Do NOT resize the swap chain on every WM_SIZE (that would stall the drag).
        m_inSizeMove = true;
        break;

    case WM_EXITSIZEMOVE:
        // Drag/resize finished (or window moved): now commit the last pending size once.
        m_inSizeMove = false;
        CommitPendingSize();
        break;

    case WM_SIZE: {
        const int newWidth = static_cast<int>(LOWORD(lParam));
        const int newHeight = static_cast<int>(HIWORD(lParam));
        if (wParam == SIZE_MINIMIZED) {
            // Minimized: client area is 0x0. Never rebuild the swap chain for this size; keep the
            // last valid buffers so restoring/minimizing stays cheap and safe.
            m_pendingWidth = 0;
            m_pendingHeight = 0;
            if (!m_minimized) {
                LOG_INFO("[window] WM_SIZE SIZE_MINIMIZED -> keep current swap chain, defer resize");
                m_minimized = true;
            }
            break;
        }
        m_minimized = false;
        // Only remember the size here. It is committed by WM_EXITSIZEMOVE for interactive drags,
        // or immediately for non-drag changes (maximize, restore, programmatic SetWindowPos).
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
        return; // minimized or no valid pending size: skip the rebuild entirely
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