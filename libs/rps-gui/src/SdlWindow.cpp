#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#ifdef __linux__
#include <X11/Xlib.h>
// Xlib.h pollutes the global namespace with macros like Status, Bool, None, etc.
// These clash with protobuf/abseil headers. Undefine them after extracting what we need.
#undef Status
#undef Bool
#undef None
#undef Above
#undef Below
#endif

#include <rps/gui/SdlWindow.hpp>
#include <rps/gui/ToolbarLayout.hpp>
#include <SDL3/SDL.h>
#include <stdexcept>
#include <string>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <spdlog/spdlog.h>

namespace rps::gui {

namespace {
// Free function for SDL_AddEventWatch — fires during Windows modal resize loop.
bool sdlEventWatcher(void* userdata, SDL_Event* event) {
    auto* self = static_cast<SdlWindow*>(userdata);
    if (event->type == SDL_EVENT_WINDOW_RESIZED) {
        self->handleResize(
            static_cast<uint32_t>(event->window.data1),
            static_cast<uint32_t>(event->window.data2)
        );
    }
    return true;
}

// --- Procedural vector icons for the plugin window top toolbar ---
// Drawn via ImDrawList so every symbol is crisp across Windows/macOS/Linux and
// independent of Dear ImGui's ASCII-only ProggyClean default font.

void drawPresetsIcon(ImDrawList* dl, ImVec2 center, float size, ImU32 col, bool expanded) {
    const float halfW = std::floor(size * 0.50f);
    const float halfH = std::floor(size * 0.42f);
    const ImVec2 rMin(std::floor(center.x - halfW) + 0.5f, std::floor(center.y - halfH) + 0.5f);
    const ImVec2 rMax(std::floor(center.x + halfW) - 0.5f, std::floor(center.y + halfH) - 0.5f);
    const float splitX = std::floor(rMin.x + (rMax.x - rMin.x) * 0.36f) + 0.5f;

    // Sidebar strip fill (stronger when sidebar is open)
    ImVec4 colVec = ImGui::ColorConvertU32ToFloat4(col);
    colVec.w *= expanded ? 0.85f : 0.38f;
    dl->AddRectFilled(ImVec2(rMin.x + 1.0f, rMin.y + 1.0f),
                      ImVec2(splitX, rMax.y - 1.0f),
                      ImGui::ColorConvertFloat4ToU32(colVec), 0.5f);

    // Outer frame + divider
    dl->AddRect(rMin, rMax, col, 1.5f, ImDrawFlags_None, 1.2f);
    dl->AddLine(ImVec2(splitX, rMin.y + 0.5f), ImVec2(splitX, rMax.y - 0.5f), col, 1.1f);

    // Directional chevron in right pane ('<' expands sidebar to left, '>' collapses it)
    const float chevCx = (splitX + rMax.x) * 0.5f;
    const float chevR = std::max(1.8f, size * 0.16f);
    const float tipDx = expanded ? chevR * 0.65f : -chevR * 0.65f;
    const float backDx = -tipDx;
    const ImVec2 p0(chevCx + backDx, center.y - chevR);
    const ImVec2 p1(chevCx + tipDx, center.y);
    const ImVec2 p2(chevCx + backDx, center.y + chevR);
    dl->AddLine(p0, p1, col, 1.3f);
    dl->AddLine(p1, p2, col, 1.3f);
}

void drawDeltaIcon(ImDrawList* dl, ImVec2 center, float size, ImU32 col, bool active) {
    const ImVec2 top(center.x, center.y - size * 0.42f);
    const ImVec2 br(center.x + size * 0.44f, center.y + size * 0.38f);
    const ImVec2 bl(center.x - size * 0.44f, center.y + size * 0.38f);
    dl->AddTriangle(top, br, bl, col, active ? 1.7f : 1.45f);
}

void drawBypassIcon(ImDrawList* dl, ImVec2 center, float size, ImU32 col, bool active) {
    constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;
    const float r = size * 0.38f;
    const ImVec2 arcCenter(center.x, center.y + 0.5f);
    const float thickness = active ? 1.7f : 1.45f;

    // 280-degree open arc leaving a clean gap at 12 o'clock (-90 deg +/- 40 deg)
    dl->PathClear();
    dl->PathArcTo(arcCenter, r, -50.0f * kDegToRad, 230.0f * kDegToRad, 16);
    dl->PathStroke(col, ImDrawFlags_None, thickness);

    // Vertical stem centered in the top gap
    dl->AddLine(ImVec2(center.x, center.y - size * 0.44f),
                ImVec2(center.x, center.y - size * 0.04f),
                col, thickness);
}

void drawLevelsIcon(ImDrawList* dl, ImVec2 center, float size, ImU32 col) {
    const float barW = 2.5f;
    const float barGap = 1.5f;
    const float totalW = barW * 3.0f + barGap * 2.0f;
    const float startX = std::floor(center.x - totalW * 0.5f);
    const float bottomY = std::floor(center.y + size * 0.42f);
    const float heights[3] = {size * 0.42f, size * 0.84f, size * 0.62f};

    for (int i = 0; i < 3; ++i) {
        const float x0 = startX + static_cast<float>(i) * (barW + barGap);
        const float y0 = std::floor(bottomY - heights[i]);
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + barW, bottomY), col, 0.75f);
    }
}

void drawOverflowIcon(ImDrawList* dl, ImVec2 center, ImVec2 btnMin, ImVec2 btnMax,
                      ImU32 col, ImU32 activeBadgeCol) {
    const float dx = 4.0f;
    const float dotR = 1.3f;
    dl->AddCircleFilled(ImVec2(center.x - dx, center.y), dotR, col, 8);
    dl->AddCircleFilled(ImVec2(center.x, center.y), dotR, col, 8);
    dl->AddCircleFilled(ImVec2(center.x + dx, center.y), dotR, col, 8);

    if (activeBadgeCol != 0) {
        dl->AddCircleFilled(ImVec2(btnMax.x - 4.0f, btnMin.y + 4.0f), 2.3f, activeBadgeCol, 10);
    }
}

void renderToolbarTooltip(const char* text, ImVec2 btnMin, ImVec2 btnMax) {
    if (!text || text[0] == '\0') return;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_NoSharedDelay)) {
        return;
    }
    // Multi-viewport platforms (Windows/macOS) can float the tooltip in its own top-level OS
    // window above the embedded native plugin child window. On Linux/X11 (viewports disabled),
    // a below-toolbar tooltip would be occluded by the X11 child container.
    if ((ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) == 0) {
        return;
    }
    ImGuiWindowClass overlayClass;
    overlayClass.ViewportFlagsOverrideSet =
        ImGuiViewportFlags_NoAutoMerge | ImGuiViewportFlags_TopMost;
    ImGui::SetNextWindowClass(&overlayClass);
    ImGui::SetNextWindowPos(ImVec2(btnMin.x, btnMax.y + 4.0f), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 4.0f));
    if (ImGui::BeginTooltip()) {
        ImGui::TextUnformatted(text);
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar();
}
} // anonymous namespace

SdlWindow::SdlWindow() = default;

SdlWindow::~SdlWindow() {
    destroy();
}

void SdlWindow::destroy() {
    shutdownImGui();
    if (m_renderer) {
        SDL_DestroyRenderer(m_renderer);
        m_renderer = nullptr;
    }
    if (m_window) {
        SDL_RemoveEventWatch(sdlEventWatcher, this);
#ifdef __linux__
        // Destroy the plugin container sub-window before destroying the SDL window
        if (m_x11Display && m_pluginContainer) {
            XDestroyWindow(static_cast<Display*>(m_x11Display),
                           static_cast<Window>(m_pluginContainer));
        }
#endif
        SDL_DestroyWindow(m_window);
        m_window = nullptr;
    }
#ifdef __linux__
    m_pluginContainer = 0;
    m_x11PluginChild = 0;
    m_x11Display = nullptr;
    m_xembedSent = false;
#endif
    m_closeRequested.store(false, std::memory_order_relaxed);
    m_pendingAlwaysOnTop.store(-1, std::memory_order_relaxed);
    m_pendingBypassState.store(-1, std::memory_order_relaxed);
    m_pendingDeltaState.store(-1, std::memory_order_relaxed);
    m_bypassActive = false;
    m_deltaActive = false;
    closeAndDrainMainThreadTasks();
    m_lastRenderTime = {};
    // Flush any stale quit/close events so they don't affect the next window
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
}

void SdlWindow::hide() {
    if (m_window) {
        SDL_HideWindow(m_window);
    }
}

void SdlWindow::show() {
    {
        std::lock_guard<std::mutex> lock(m_taskMutex);
        m_tasksClosed = false;
    }
    if (m_window) {
        SDL_ShowWindow(m_window);
        raise();
    }
}

void SdlWindow::raise() {
    if (!m_window) return;
    SDL_ShowWindow(m_window);
    SDL_RaiseWindow(m_window);
#ifdef _WIN32
    SDL_PropertiesID props = SDL_GetWindowProperties(m_window);
    if (props) {
        auto* hwnd = static_cast<HWND>(
            SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        if (hwnd) {
            if (IsIconic(hwnd)) {
                ShowWindow(hwnd, SW_RESTORE);
            }
            BringWindowToTop(hwnd);
            SetForegroundWindow(hwnd);
        }
    }
#endif
}

void SdlWindow::setAlwaysOnTop(bool onTop) {
    m_pendingAlwaysOnTop.store(onTop ? 1 : 0, std::memory_order_release);
    // Push a user event to wake SDL_WaitEventTimeout immediately on the main thread.
    SDL_Event event{};
    event.type = SDL_EVENT_USER;
    event.user.code = 1;
    SDL_PushEvent(&event);
}

void SdlWindow::applyPendingAlwaysOnTop() {
    const int pending = m_pendingAlwaysOnTop.exchange(-1, std::memory_order_acq_rel);
    if (pending != -1 && m_window) {
        const bool enable = (pending != 0);
        if (!SDL_SetWindowAlwaysOnTop(m_window, enable)) {
            spdlog::warn("SDL_SetWindowAlwaysOnTop({}) failed: {}", enable, SDL_GetError());
        }
    }
}

void SdlWindow::setBypassState(bool bypassed) {
    m_pendingBypassState.store(bypassed ? 1 : 0, std::memory_order_release);
    SDL_Event event{};
    event.type = SDL_EVENT_USER;
    event.user.code = 3;
    SDL_PushEvent(&event);
}

void SdlWindow::applyPendingBypassState() {
    const int pending = m_pendingBypassState.exchange(-1, std::memory_order_acq_rel);
    if (pending != -1) {
        m_bypassActive = (pending != 0);
        if (m_bypassActive) {
            m_deltaActive = false;
        }
    }
}

void SdlWindow::setDeltaState(bool delta) {
    m_pendingDeltaState.store(delta ? 1 : 0, std::memory_order_release);
    SDL_Event event{};
    event.type = SDL_EVENT_USER;
    event.user.code = 4;
    SDL_PushEvent(&event);
}

void SdlWindow::applyPendingDeltaState() {
    const int pending = m_pendingDeltaState.exchange(-1, std::memory_order_acq_rel);
    if (pending != -1) {
        m_deltaActive = (pending != 0);
        if (m_deltaActive) {
            m_bypassActive = false;
        }
    }
}

bool SdlWindow::postMainThreadTask(std::function<void()> task) {
    if (!task) return true;
    {
        std::lock_guard<std::mutex> lock(m_taskMutex);
        if (m_tasksClosed) {
            return false;
        }
        m_mainTasks.push(std::move(task));
    }
    SDL_Event event{};
    event.type = SDL_EVENT_USER;
    event.user.code = 2;
    SDL_PushEvent(&event);
    return true;
}

void SdlWindow::drainMainThreadTasks() {
    std::queue<std::function<void()>> local;
    {
        std::lock_guard<std::mutex> lock(m_taskMutex);
        std::swap(local, m_mainTasks);
    }
    while (!local.empty()) {
        auto fn = std::move(local.front());
        local.pop();
        if (fn) {
            fn();
        }
    }
}

void SdlWindow::closeAndDrainMainThreadTasks() {
    std::queue<std::function<void()>> local;
    {
        std::lock_guard<std::mutex> lock(m_taskMutex);
        m_tasksClosed = true;
        std::swap(local, m_mainTasks);
    }
    while (!local.empty()) {
        auto fn = std::move(local.front());
        local.pop();
        if (fn) {
            fn();
        }
    }
}

void SdlWindow::create(const std::string& title, uint32_t width, uint32_t height,
                        bool resizable, bool enableSidebar) {
    // Flush any stale events from a previous window
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    // Reset state that persists across destroy/create on the same SdlWindow instance.
    // m_closeRequested stays true from a previous close — without resetting it,
    // pollEvents() would return false immediately on the second open.
    m_closeRequested.store(false, std::memory_order_relaxed);
    m_pendingAlwaysOnTop.store(-1, std::memory_order_relaxed);
    m_pendingBypassState.store(-1, std::memory_order_relaxed);
    m_pendingDeltaState.store(-1, std::memory_order_relaxed);
    m_bypassActive = false;
    m_deltaActive = false;
    {
        std::lock_guard<std::mutex> lock(m_taskMutex);
        m_tasksClosed = false;
        std::queue<std::function<void()>> empty;
        std::swap(m_mainTasks, empty);
    }
#ifdef __linux__
    m_x11PluginChild = 0;
    m_x11Display = nullptr;
    m_pluginContainer = 0;
#endif
    m_sidebarEnabled = enableSidebar;

    // If sidebar is enabled, make the window wider/taller to accommodate sidebar + toolbar
    uint32_t totalWidth = width;
    uint32_t totalHeight = height;
    if (m_sidebarEnabled) {
        totalWidth += getSidebarWidth();
        totalHeight += kToolbarHeight;
    }

    // Don't set SDL_WINDOW_RESIZABLE — resizing is driven by the plugin's own
    // resize control (request_resize → m_window.resize()). SDL_SetWindowSize
    // still works programmatically without this flag.
    Uint32 flags = 0;
    (void)resizable;

#ifdef _WIN32
    // Prevent SDL from painting black over the entire client area (including
    // plugin child HWNDs) during WM_ERASEBKGND. SDL3's default handler calls
    // FillRect(GetDC(hwnd), &client_rect, black_brush), which overwrites plugin
    // content on every resize. Must be set before SDL_CreateWindow.
    SDL_SetHint(SDL_HINT_WINDOWS_ERASE_BACKGROUND_MODE, "never");

    // Preserve existing pixel content during SDL's internal programmatic resizes.
    // SDL3 defaults copybits_flag to SWP_NOCOPYBITS, which tells Windows to
    // discard old pixel content when SetWindowPos is called (causes flash).
    // Setting this hint makes SDL use 0 instead, preserving the rendered
    // plugin content during resize transitions.
    SDL_SetHint("SDL_WINDOW_RETAIN_CONTENT", "1");
#endif


    m_window = SDL_CreateWindow(
        title.c_str(),
        static_cast<int>(totalWidth),
        static_cast<int>(totalHeight),
        flags
    );
    if (!m_window) {
        throw std::runtime_error(std::string("SDL_CreateWindow failed: ") + SDL_GetError());
    }

    // Register event watcher for live resize on Windows.
    SDL_AddEventWatch(sdlEventWatcher, this);

    // Create renderer + ImGui if sidebar enabled
    if (m_sidebarEnabled) {
        m_renderer = SDL_CreateRenderer(m_window, nullptr);
        if (!m_renderer) {
            spdlog::warn("Failed to create SDL_Renderer: {} — sidebar disabled", SDL_GetError());
            m_sidebarEnabled = false;
        } else {
            initImGui();
        }
    }

    // Initialize position tracking for left-edge drag detection
    SDL_GetWindowPosition(m_window, &m_prevWinX, nullptr);
    SDL_GetWindowSize(m_window, &m_prevWinW, nullptr);

#ifdef __linux__
    // Create X11 sub-window as the plugin container, positioned below toolbar
    // and to the right of sidebar. The plugin embeds into this container,
    // so its (0,0) is naturally at (sidebarW, toolbarH) in the SDL window.
    // This eliminates the position fight between enforceChildPosition and
    // the plugin's own layout code.
    if (m_sidebarEnabled) {
        SDL_PropertiesID props = SDL_GetWindowProperties(m_window);
        if (props) {
            auto* display = static_cast<Display*>(
                SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
            auto parent = static_cast<Window>(
                SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
            if (display && parent) {
                m_x11Display = display;
                m_pluginContainer = XCreateSimpleWindow(
                    display, parent,
                    static_cast<int>(getSidebarWidth()),
                    static_cast<int>(kToolbarHeight),
                    width, height,
                    0, 0, 0);
                XMapWindow(display, static_cast<Window>(m_pluginContainer));
                // XSync (not XFlush) ensures the X server has fully processed
                // the window creation before the plugin's own Display connection
                // tries to use it in set_parent().
                XSync(display, 0);
                spdlog::info("Created X11 plugin container: 0x{:x} at ({},{}) {}x{}",
                             m_pluginContainer, getSidebarWidth(), kToolbarHeight, width, height);
            }
        }
    }
#endif
}

void SdlWindow::initImGui() {
    if (m_imguiInitialized) return;

    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
#ifndef __linux__
    // Multi-viewport creates additional platform windows. On Linux/X11, this
    // can interfere with mouse event routing to the plugin's child window
    // (grabs the pointer during drags). Safe on Windows/macOS.
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
#endif
    // Disable imgui.ini saving
    io.IniFilename = nullptr;

    // Style: dark theme with slight customization
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.WindowBorderSize = 0.0f;
    style.FrameRounding = 3.0f;
    style.FramePadding = ImVec2(6.0f, 4.0f);
    style.ItemSpacing = ImVec2(8.0f, 4.0f);

    // Make the sidebar background darker
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.12f, 0.12f, 0.14f, 1.0f);

    ImGui_ImplSDL3_InitForSDLRenderer(m_window, m_renderer);
    ImGui_ImplSDLRenderer3_Init(m_renderer); // Initialize Dear ImGui
    m_imguiInitialized = true;
    if (m_sidebarEnabled) {
        spdlog::info("Dear ImGui initialized for sidebar");
    }


}

void SdlWindow::shutdownImGui() {
    if (!m_imguiInitialized) return;

    if (m_imguiInitialized) {
        ImGui_ImplSDLRenderer3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        m_imguiInitialized = false;
    }



    if (m_renderer) {
        // This block was already present, but the user's snippet cut it off.
        // It should remain here.
    }
}

void* SdlWindow::getNativeHandle() const {
    if (!m_window) {
        throw std::runtime_error("SdlWindow: window not created");
    }

    SDL_PropertiesID props = SDL_GetWindowProperties(m_window);
    if (!props) {
        throw std::runtime_error("SdlWindow: failed to get window properties");
    }

#ifdef _WIN32
    void* hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (!hwnd) {
        throw std::runtime_error("SdlWindow: failed to get Win32 HWND");
    }
    return hwnd;
#elif defined(__APPLE__)
    void* nsview = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
    if (!nsview) {
        throw std::runtime_error("SdlWindow: failed to get Cocoa NSWindow");
    }
    return nsview;
#elif defined(__linux__)
    // Return the plugin container sub-window if it exists (sidebar enabled).
    // The plugin embeds into the container, not the main SDL window.
    if (m_pluginContainer) {
        return reinterpret_cast<void*>(m_pluginContainer);
    }
    // Fallback: no container (sidebar disabled) — return SDL window directly
    auto xwindow = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    if (xwindow) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(xwindow));
    }
    throw std::runtime_error("SdlWindow: no supported window handle found on Linux (X11 required)");
#else
    throw std::runtime_error("SdlWindow: unsupported platform");
#endif
}

void SdlWindow::resize(uint32_t width, uint32_t height) {
    if (!m_window) return;

    uint32_t totalWidth = width;
    uint32_t totalHeight = height;
    if (m_sidebarEnabled) {
        totalWidth += getSidebarWidth();
        totalHeight += kToolbarHeight;
    }

    spdlog::info("SdlWindow::resize: {}x{} -> SDL total {}x{}", width, height, totalWidth, totalHeight);
    SDL_SetWindowSize(m_window, static_cast<int>(totalWidth), static_cast<int>(totalHeight));

#ifdef __linux__
    // Resize the plugin container immediately so the plugin sees the correct
    // parent size right away. Without this, the container stays at the old size
    // until handleResize→repositionChildHwnd fires, causing the plugin to
    // fire more request_resize calls in a feedback loop.
    if (m_x11Display && m_pluginContainer && m_sidebarEnabled) {
        XMoveResizeWindow(static_cast<Display*>(m_x11Display),
                          static_cast<Window>(m_pluginContainer),
                          static_cast<int>(getSidebarWidth()),
                          static_cast<int>(kToolbarHeight),
                          width, height);
        XFlush(static_cast<Display*>(m_x11Display));
    }
#endif
}

void SdlWindow::setMinimumSize(uint32_t width, uint32_t height) {
    if (m_window) {
        uint32_t totalWidth = width;
        uint32_t totalHeight = height;
        if (m_sidebarEnabled) {
            totalWidth += getSidebarWidth();
            totalHeight += kToolbarHeight;
        }
        SDL_SetWindowMinimumSize(m_window, static_cast<int>(totalWidth), static_cast<int>(totalHeight));
    }
}

void SdlWindow::setMaximumSize(uint32_t width, uint32_t height) {
    if (m_window) {
        uint32_t totalWidth = width;
        uint32_t totalHeight = height;
        if (m_sidebarEnabled) {
            totalWidth += getSidebarWidth();
            totalHeight += kToolbarHeight;
        }
        SDL_SetWindowMaximumSize(m_window, static_cast<int>(totalWidth), static_cast<int>(totalHeight));
    }
}

bool SdlWindow::pollEvents(ResizeCallback /*resizeCb*/) {
    if (m_closeRequested.load(std::memory_order_relaxed)) {
        closeAndDrainMainThreadTasks();
        return false;
    }

    applyPendingAlwaysOnTop();
    applyPendingBypassState();
    applyPendingDeltaState();
    drainMainThreadTasks();

    // Block on the OS message queue for up to 16ms (~60Hz).
    SDL_Event event;
    if (SDL_WaitEventTimeout(&event, 16)) {
        do {
            bool inPluginArea = false;

#ifdef __linux__
            // Check if this mouse event is in the plugin child area.
            // If so, don't pass it to ImGui — the child window receives
            // native X11 events directly.
            if (m_sidebarEnabled &&
                (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                 event.type == SDL_EVENT_MOUSE_BUTTON_UP ||
                 event.type == SDL_EVENT_MOUSE_MOTION ||
                 event.type == SDL_EVENT_MOUSE_WHEEL)) {

                float my = (event.type == SDL_EVENT_MOUSE_MOTION) ? event.motion.y
                         : (event.type == SDL_EVENT_MOUSE_WHEEL) ? event.wheel.mouse_y
                         : event.button.y;
                float toolbarH = static_cast<float>(getToolbarHeight());
                float sidebarW = static_cast<float>(getSidebarWidth());
                float mx = (event.type == SDL_EVENT_MOUSE_MOTION) ? event.motion.x
                         : (event.type == SDL_EVENT_MOUSE_WHEEL) ? event.wheel.mouse_x
                         : event.button.x;

                if (my > toolbarH && mx > sidebarW) {
                    inPluginArea = true;
                    m_mouseInPluginArea = true;
                } else {
                    m_mouseInPluginArea = false;
                }
            }

#endif // __linux__

            // Feed events to ImGui if toolbar active — but NOT mouse events
            // in the plugin area (those go to the child via native X11)
            if (m_imguiInitialized && !inPluginArea) {
                ImGui_ImplSDL3_ProcessEvent(&event);
            }

            switch (event.type) {
                case SDL_EVENT_QUIT:
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    closeAndDrainMainThreadTasks();
                    return false;
                default:
                    break;
            }
        } while (SDL_PollEvent(&event));
    }

    applyPendingAlwaysOnTop();
    applyPendingBypassState();
    applyPendingDeltaState();
    drainMainThreadTasks();

    // Render toolbar/sidebar if ImGui active and plugin container exists,
    // throttled to ~60Hz so rapid mouse motion never triggers 500+ Hz ImGui redraws.
    if (m_imguiInitialized && m_renderer && hasPluginChild()) {
        const auto now = std::chrono::steady_clock::now();
        if (m_lastRenderTime.time_since_epoch().count() == 0 ||
            now - m_lastRenderTime >= std::chrono::milliseconds(16)) {
            renderSidebar();
            m_lastRenderTime = now;
        }
    }

    return true;
}

void SdlWindow::renderToolbar(int winW, int winH) {
    (void)winH;
    const float toolbarH = static_cast<float>(kToolbarHeight);
    const float sidebarW = static_cast<float>(getSidebarWidth());
    const float toolbarX = sidebarW;
    const float toolbarW = std::max(0.0f, static_cast<float>(winW) - sidebarW);

    ImGui::SetNextWindowPos(ImVec2(toolbarX, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(toolbarW, toolbarH));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 4.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.10f, 0.10f, 0.12f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_NavHighlight, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.10f, 0.10f, 0.12f, 1.0f));
    ImGui::Begin("##Toolbar", nullptr,
                 ImGuiWindowFlags_NoTitleBar |
                 ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoCollapse |
                 ImGuiWindowFlags_NoScrollbar |
                 ImGuiWindowFlags_NoBringToFrontOnFocus |
                 ImGuiWindowFlags_NoNav);

    const float btnH = toolbarH - 8.0f;
    const float btnY = 4.0f;

    // Measure current font widths for responsive 4-tier layout computation
    ToolbarMetrics metrics;
    metrics.presetsFullTextW = ImGui::CalcTextSize("Presets").x;
    metrics.deltaFullTextW = ImGui::CalcTextSize("Delta").x;
    metrics.bypassFullTextW = ImGui::CalcTextSize("Bypass").x;
    metrics.levelsFullTextW = ImGui::CalcTextSize("Output Levels").x;
    metrics.presetsCompactTextW = metrics.presetsFullTextW;
    metrics.bypassCompactTextW = ImGui::CalcTextSize("Byp").x;
    metrics.levelsCompactTextW = ImGui::CalcTextSize("Lvl").x;

    const ToolbarLayoutPlan plan = computeToolbarLayout(toolbarW, metrics);
    const float iconSize = metrics.iconSize;
    const float iconTextGap = (plan.mode == ToolbarMode::Compact)
                                  ? std::max(3.0f, metrics.iconTextGap - 1.0f)
                                  : metrics.iconTextGap;
    const ImU32 textCol = ImGui::GetColorU32(ImGuiCol_Text);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    auto drawIconTextButton = [&](const char* hiddenId,
                                  const ToolbarButtonSlot& slot,
                                  const char* label,
                                  const char* tooltip,
                                  const auto& drawIconFn,
                                  ImVec2* outBtnMax = nullptr) -> bool {
        ImGui::SetCursorPos(ImVec2(slot.x, btnY));
        const bool clicked = ImGui::Button(hiddenId, ImVec2(slot.width, btnH));
        const ImVec2 btnMin = ImGui::GetItemRectMin();
        const ImVec2 btnMax = ImGui::GetItemRectMax();
        if (outBtnMax) {
            *outBtnMax = btnMax;
        }
        const float cy = (btnMin.y + btnMax.y) * 0.5f;

        if (label && label[0] != '\0') {
            const ImVec2 textSz = ImGui::CalcTextSize(label);
            const float contentW = iconSize + iconTextGap + textSz.x;
            const float startX = std::floor(btnMin.x + (slot.width - contentW) * 0.5f);
            drawIconFn(ImVec2(startX + iconSize * 0.5f, cy), btnMin, btnMax);
            dl->AddText(ImVec2(startX + iconSize + iconTextGap, std::floor(cy - textSz.y * 0.5f)),
                        textCol, label);
        } else {
            drawIconFn(ImVec2((btnMin.x + btnMax.x) * 0.5f, cy), btnMin, btnMax);
        }

        renderToolbarTooltip(tooltip, btnMin, btnMax);
        return clicked;
    };

    ImVec2 overflowBtnMax{};
    for (size_t i = 0; i < plan.slotCount; ++i) {
        const ToolbarButtonSlot& slot = plan.slots[i];
        switch (slot.item) {
            case ToolbarItem::Presets: {
                const bool expanded = !m_sidebarCollapsed;
                if (expanded) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24f, 0.36f, 0.54f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.30f, 0.44f, 0.64f, 1.0f));
                }
                const char* label = slot.showLabel ? "Presets" : nullptr;
                const char* tip = expanded ? "Hide Presets" : "Show Presets";
                if (drawIconTextButton(
                        "##ToolbarPresets", slot, label, tip,
                        [&](ImVec2 c, ImVec2, ImVec2) {
                            drawPresetsIcon(dl, c, iconSize, textCol, expanded);
                        })) {
                    toggleSidebar(expanded);
                }
                if (expanded) {
                    ImGui::PopStyleColor(2);
                }
                break;
            }
            case ToolbarItem::Delta: {
                const bool wasActive = m_deltaActive;
                if (wasActive) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.55f, 0.10f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.85f, 0.65f, 0.15f, 1.0f));
                }
                const char* label = slot.showLabel ? "Delta" : nullptr;
                const char* tip = wasActive ? "Delta: Active (Wet - Dry)" : "Delta (Wet - Dry)";
                if (drawIconTextButton(
                        "##ToolbarDelta", slot, label, tip,
                        [&](ImVec2 c, ImVec2, ImVec2) {
                            drawDeltaIcon(dl, c, iconSize, textCol, wasActive);
                        })) {
                    m_deltaActive = !m_deltaActive;
                    if (m_deltaActive) {
                        m_bypassActive = false;
                    }
                    if (m_toolbarCallbacks.onDeltaChanged) {
                        m_toolbarCallbacks.onDeltaChanged(m_deltaActive);
                    }
                }
                if (wasActive) {
                    ImGui::PopStyleColor(2);
                }
                break;
            }
            case ToolbarItem::Bypass: {
                const bool wasActive = m_bypassActive;
                if (wasActive) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.20f, 0.20f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90f, 0.30f, 0.30f, 1.0f));
                }
                const char* label = slot.showLabel ? (slot.compactLabel ? "Byp" : "Bypass") : nullptr;
                const char* tip = wasActive ? "Bypass: Active" : "Bypass";
                if (drawIconTextButton(
                        "##ToolbarBypass", slot, label, tip,
                        [&](ImVec2 c, ImVec2, ImVec2) {
                            drawBypassIcon(dl, c, iconSize, textCol, wasActive);
                        })) {
                    m_bypassActive = !m_bypassActive;
                    if (m_bypassActive) {
                        m_deltaActive = false;
                    }
                    if (m_toolbarCallbacks.onBypassChanged) {
                        m_toolbarCallbacks.onBypassChanged(m_bypassActive);
                    }
                }
                if (wasActive) {
                    ImGui::PopStyleColor(2);
                }
                break;
            }
            case ToolbarItem::OutputLevels: {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.20f, 0.22f, 1.0f));
                const char* label = slot.showLabel ? (slot.compactLabel ? "Lvl" : "Output Levels") : nullptr;
                drawIconTextButton(
                    "##ToolbarLevels", slot, label, "Output Levels",
                    [&](ImVec2 c, ImVec2, ImVec2) {
                        drawLevelsIcon(dl, c, iconSize, textCol);
                    });
                ImGui::PopStyleColor();
                break;
            }
            case ToolbarItem::Overflow: {
                ImU32 badgeCol = 0;
                if (plan.overflowBypass && m_bypassActive) {
                    badgeCol = IM_COL32(235, 68, 68, 255);
                } else if (plan.overflowDelta && m_deltaActive) {
                    badgeCol = IM_COL32(225, 165, 30, 255);
                }
                if (drawIconTextButton(
                        "##ToolbarOverflowBtn", slot, nullptr, "More controls",
                        [&](ImVec2 c, ImVec2 bMin, ImVec2 bMax) {
                            drawOverflowIcon(dl, c, bMin, bMax, textCol, badgeCol);
                        },
                        &overflowBtnMax)) {
                    ImGui::OpenPopup("##ToolbarOverflow");
                }
                break;
            }
        }
    }

    if (plan.hasOverflow()) {
        if (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
            ImGuiWindowClass popupClass;
            popupClass.ViewportFlagsOverrideSet =
                ImGuiViewportFlags_NoAutoMerge | ImGuiViewportFlags_TopMost;
            ImGui::SetNextWindowClass(&popupClass);
        }
        ImGui::SetNextWindowPos(ImVec2(overflowBtnMax.x, overflowBtnMax.y + 2.0f),
                                ImGuiCond_Appearing, ImVec2(1.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 6.0f));
        if (ImGui::BeginPopup("##ToolbarOverflow")) {
            if (plan.overflowPresets) {
                const bool expanded = !m_sidebarCollapsed;
                if (ImGui::MenuItem(expanded ? "Hide Presets" : "Show Presets", nullptr, expanded)) {
                    toggleSidebar(expanded);
                }
            }
            if (plan.overflowDelta) {
                if (ImGui::MenuItem("Delta", nullptr, m_deltaActive)) {
                    m_deltaActive = !m_deltaActive;
                    if (m_deltaActive) {
                        m_bypassActive = false;
                    }
                    if (m_toolbarCallbacks.onDeltaChanged) {
                        m_toolbarCallbacks.onDeltaChanged(m_deltaActive);
                    }
                }
            }
            if (plan.overflowBypass) {
                if (ImGui::MenuItem("Bypass", nullptr, m_bypassActive)) {
                    m_bypassActive = !m_bypassActive;
                    if (m_bypassActive) {
                        m_deltaActive = false;
                    }
                    if (m_toolbarCallbacks.onBypassChanged) {
                        m_toolbarCallbacks.onBypassChanged(m_bypassActive);
                    }
                }
            }
            if (plan.overflowLevels) {
                ImGui::MenuItem("Output Levels", nullptr, false, false);
            }
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();
    }

    ImGui::End();
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
}

void SdlWindow::renderSidebar() {
    // Start ImGui frame
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    // Get window size
    int winW = 0, winH = 0;
    SDL_GetWindowSize(m_window, &winW, &winH);

    // Render toolbar first (always visible)
    renderToolbar(winW, winH);

    // Current effective sidebar width
    uint32_t effectiveWidth = getSidebarWidth();

    // Sidebar takes full window height (toolbar is beside it, not above)
    float sidebarY = 0.0f;
    float sidebarH = static_cast<float>(winH);

    // --- Splitter: only active when sidebar is expanded ---
    if (!m_sidebarCollapsed) {
        ImGuiIO& io = ImGui::GetIO();
        float splitterX = static_cast<float>(effectiveWidth);
        const float splitterHalfW = 4.0f;

        bool hovered = (io.MousePos.x >= splitterX - splitterHalfW &&
                        io.MousePos.x <= splitterX + splitterHalfW &&
                        io.MousePos.y >= sidebarY &&
                        io.MousePos.y <= static_cast<float>(winH));

        if (hovered || m_splitterDragging) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }

        if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            m_splitterDragging = true;
        }
        if (m_splitterDragging) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                float delta = io.MouseDelta.x;
                if (delta != 0.0f) {
                    int newWidth = static_cast<int>(m_sidebarWidth) + static_cast<int>(delta);
                    if (newWidth < 150) newWidth = 150;
                    if (newWidth > winW - 100) newWidth = winW - 100;

                    if (static_cast<uint32_t>(newWidth) != m_sidebarWidth) {
                        m_sidebarWidth = static_cast<uint32_t>(newWidth);
                        handleResize(static_cast<uint32_t>(winW), static_cast<uint32_t>(winH));
                    }
                }
            } else {
                m_splitterDragging = false;
            }
        }
    }

    if (m_sidebarCollapsed) {
        // ===== COLLAPSED: no sidebar panel, only toolbar button =====
    } else {
        // ===== EXPANDED: full preset browser sidebar =====
        ImGui::SetNextWindowPos(ImVec2(0, sidebarY));
        ImGui::SetNextWindowSize(ImVec2(static_cast<float>(m_sidebarWidth), sidebarH));
        ImGui::Begin("##Sidebar", nullptr,
                     ImGuiWindowFlags_NoTitleBar |
                     ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

        // Header row: "PRESETS"
        ImGui::TextDisabled("PRESETS");
        ImGui::Separator();
        ImGui::Spacing();

        // --- Category tree dropdown ---
        // Build category tree from preset data
        struct CatNode {
            std::string fullPath;
            int count = 0;  // Number of presets at this exact category
            std::map<std::string, CatNode> children;

            // Recursive total: this node + all descendants
            int totalCount() const {
                int total = count;
                for (const auto& [_, c] : children) total += c.totalCount();
                return total;
            }
        };
        CatNode catRoot;
        for (int pi = 0; pi < m_presets.presets_size(); ++pi) {
            const auto& preset = m_presets.presets(pi);
            if (preset.category().empty()) continue;
            // Split by '|' (VST3) or '/' (CLAP)
            std::string cat = preset.category();
            CatNode* node = &catRoot;
            std::string pathSoFar;
            size_t start = 0;
            while (start < cat.size()) {
                size_t sepPipe = cat.find('|', start);
                size_t sepSlash = cat.find('/', start);
                size_t sep = std::min(sepPipe, sepSlash);
                std::string part = (sep == std::string::npos) ? cat.substr(start) : cat.substr(start, sep - start);
                if (!part.empty()) {
                    if (!pathSoFar.empty()) pathSoFar += '|';
                    pathSoFar += part;
                    auto& child = node->children[part];
                    child.fullPath = pathSoFar;
                    node = &child;
                }
                start = (sep == std::string::npos) ? cat.size() : sep + 1;
            }
            // Increment count on the leaf node
            node->count++;
        }

        // Determine preview text for the combobox
        std::string comboPreview;
        if (m_allCategoriesSelected) {
            comboPreview = "All";
        } else if (m_selectedCategories.empty()) {
            comboPreview = "None";
        } else if (m_selectedCategories.size() == 1) {
            comboPreview = *m_selectedCategories.begin();
        } else {
            comboPreview = std::to_string(m_selectedCategories.size()) + " selected";
        }

        ImGui::SetNextItemWidth(-FLT_MIN);
        // Allow the combo popup to grow tall for deep category trees
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, static_cast<float>(winH) * 0.8f));
        if (ImGui::BeginCombo("##CatFilter", comboPreview.c_str())) {
            // "All" toggle at the top
            bool allChecked = m_allCategoriesSelected;
            if (ImGui::Checkbox("All", &allChecked)) {
                m_allCategoriesSelected = allChecked;
                if (allChecked) {
                    m_selectedCategories.clear();
                }
            }
            ImGui::Separator();

            if (catRoot.children.empty()) {
                ImGui::TextDisabled("No categories available");
            } else {
                // Recursive tree rendering lambda
                std::function<void(const std::map<std::string, CatNode>&)> renderTree;
                renderTree = [&](const std::map<std::string, CatNode>& children) {
                    for (const auto& [label, child] : children) {
                        bool isSelected = m_selectedCategories.contains(child.fullPath);
                        int total = child.totalCount();
                        std::string displayLabel = label + " (" + std::to_string(total) + ")";

                        if (child.children.empty()) {
                            // Leaf node: just a checkbox
                            bool checked = isSelected;
                            if (ImGui::Checkbox(displayLabel.c_str(), &checked)) {
                                m_allCategoriesSelected = false;
                                if (checked) {
                                    m_selectedCategories.insert(child.fullPath);
                                } else {
                                    m_selectedCategories.erase(child.fullPath);
                                }
                            }
                        } else {
                            // Branch node: tree node with checkbox
                            ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_DefaultOpen;
                            bool nodeOpen = ImGui::TreeNodeEx(("##tree_" + child.fullPath).c_str(), flags);

                            ImGui::SameLine();
                            bool checked = isSelected;
                            if (ImGui::Checkbox(displayLabel.c_str(), &checked)) {
                                m_allCategoriesSelected = false;
                                if (checked) {
                                    m_selectedCategories.insert(child.fullPath);
                                } else {
                                    m_selectedCategories.erase(child.fullPath);
                                }
                            }

                            if (nodeOpen) {
                                renderTree(child.children);
                                ImGui::TreePop();
                            }
                        }
                    }
                };
                renderTree(catRoot.children);
            }

            ImGui::EndCombo();
        }
        ImGui::Spacing();

        // Search bar
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##Filter", "Search...", m_presetFilter, sizeof(m_presetFilter));
        ImGui::Spacing();

        ImGui::BeginChild("PresetListScroll", ImVec2(0, 0), true);

        if (m_presets.presets_size() == 0) {
            ImGui::TextDisabled("No presets found.");
        } else {
            std::string filterLower = m_presetFilter;
            std::transform(filterLower.begin(), filterLower.end(), filterLower.begin(), ::tolower);

            // Build filtered index list
            std::vector<int> filteredIndices;
            filteredIndices.reserve(m_presets.presets_size());

            for (int i = 0; i < m_presets.presets_size(); ++i) {
                const auto& preset = m_presets.presets(i);

                // Category filter
                if (!m_allCategoriesSelected) {
                    if (m_selectedCategories.empty()) {
                        // "None" selected — hide everything
                        continue;
                    }
                    // Check if preset's category matches any selected category
                    bool catMatch = false;
                    if (!preset.category().empty()) {
                        // Normalize to '|' separator to match tree paths
                        std::string cat = preset.category();
                        std::replace(cat.begin(), cat.end(), '/', '|');
                        // Check exact match
                        if (m_selectedCategories.contains(cat)) {
                            catMatch = true;
                        }
                        // Check parent path matches (e.g., if "Fx" is selected, "Fx|EQ" matches)
                        if (!catMatch) {
                            for (const auto& sel : m_selectedCategories) {
                                if (cat.starts_with(sel + "|")) {
                                    catMatch = true;
                                    break;
                                }
                            }
                        }
                    }
                    // Uncategorized presets don't match any specific category
                    if (!catMatch) continue;
                }

                // Text filter
                if (!filterLower.empty()) {
                    std::string nameLower = preset.name();
                    std::string authorLower = preset.creator();
                    std::transform(nameLower.begin(), nameLower.end(), nameLower.begin(), ::tolower);
                    std::transform(authorLower.begin(), authorLower.end(), authorLower.begin(), ::tolower);

                    if (nameLower.find(filterLower) == std::string::npos &&
                        authorLower.find(filterLower) == std::string::npos) {
                        continue;
                    }
                }
                filteredIndices.push_back(i);
            }

            if (ImGui::BeginTable("PresetsTable", 1,
                ImGuiTableFlags_Sortable |
                ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
                ImGuiTableFlags_ScrollY)) {

                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                // Sort
                if (ImGuiTableSortSpecs* sortSpecs = ImGui::TableGetSortSpecs()) {
                    if (sortSpecs->SpecsDirty || true) {
                        const auto& presets = m_presets;
                        std::stable_sort(filteredIndices.begin(), filteredIndices.end(),
                            [&presets, sortSpecs](int lhs, int rhs) {
                                for (int n = 0; n < sortSpecs->SpecsCount; ++n) {
                                    const ImGuiTableColumnSortSpecs& spec = sortSpecs->Specs[n];
                                    int cmp = presets.presets(lhs).name().compare(
                                              presets.presets(rhs).name());
                                    if (cmp != 0) {
                                        return (spec.SortDirection == ImGuiSortDirection_Ascending) ? cmp < 0 : cmp > 0;
                                    }
                                }
                                return lhs < rhs;
                            });
                        sortSpecs->SpecsDirty = false;
                    }
                }

                for (int idx : filteredIndices) {
                    const auto& preset = m_presets.presets(idx);

                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();

                    const bool isSelected = (m_selectedPresetIndex == idx);

                    // Build display text: "Name" or "Name  — Author"
                    ImGui::PushID(idx);
                    if (ImGui::Selectable(preset.name().c_str(), isSelected, ImGuiSelectableFlags_SpanAllColumns)) {
                        m_selectedPresetIndex = idx;
                        if (m_presetSelectedCb) {
                            m_presetSelectedCb(preset.id());
                        }
                    }

                    // Append dimmed author suffix on the same line
                    if (!preset.creator().empty()) {
                        ImGui::SameLine();
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
                        ImGui::TextUnformatted(preset.creator().c_str());
                        ImGui::PopStyleColor();
                    }
                    ImGui::PopID();

                    if (isSelected && ImGui::IsWindowAppearing()) {
                        ImGui::SetScrollHereY();
                    }
                }
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();
        ImGui::End();
    }

    // Render ImGui
    ImGui::Render();

    // Clear the back buffer before drawing. On X11, the plugin's child window
    // has its own surface managed by the compositor — clearing the parent's
    // renderer buffer does not affect it. Without this, the GL back buffer
    // contains stale pixels from previous frames (double-buffering), causing
    // ghost artifacts during resize.
    SDL_SetRenderDrawColor(m_renderer, 0, 0, 0, 255);
    SDL_RenderClear(m_renderer);

    // Sidebar background (full height, left side)
    if (!m_sidebarCollapsed) {
        SDL_FRect sidebarFillRect{0.0f, 0.0f,
                                  static_cast<float>(getSidebarWidth()),
                                  static_cast<float>(winH)};
        SDL_SetRenderDrawColor(m_renderer, 30, 30, 36, 255);
        SDL_RenderFillRect(m_renderer, &sidebarFillRect);
    }

    // Toolbar background (top strip, to the right of sidebar)
    float tbX = static_cast<float>(getSidebarWidth());
    SDL_FRect toolbarFillRect{tbX, 0.0f, static_cast<float>(winW) - tbX, static_cast<float>(kToolbarHeight)};
    SDL_SetRenderDrawColor(m_renderer, 25, 25, 30, 255);
    SDL_RenderFillRect(m_renderer, &toolbarFillRect);

    // Render ImGui draw data
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), m_renderer);

    SDL_RenderPresent(m_renderer);

    // Update and Render additional Platform Windows (for Viewports if enabled)
    ImGuiIO& io = ImGui::GetIO();
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
        ImGui::UpdatePlatformWindows();
        ImGui::RenderPlatformWindowsDefault();
    }
}

void SdlWindow::renderDuringResize() {
    if (m_inResizeRender) return;  // Prevent re-entrancy
    if (!m_imguiInitialized || !m_renderer) return;

    m_inResizeRender = true;
    renderSidebar();
    m_inResizeRender = false;
}

void SdlWindow::setResizeCallback(ResizeCallback cb) {
    m_resizeCb = std::move(cb);
}

void SdlWindow::handleResize(uint32_t width, uint32_t height) {
    if (!m_window) return;

    // Since SDL_WINDOW_RESIZABLE is off, ALL resize events are responses to our
    // own SDL_SetWindowSize calls. There are no user-initiated WM drags.
    // We do NOT fire m_resizeCb here — the plugin drives resizing through
    // request_resize → onPluginRequestResize, not through SDL events.
    // Firing the callback would create a feedback loop.

    // Update tracking state for position detection
    SDL_GetWindowPosition(m_window, &m_prevWinX, nullptr);
    m_prevWinW = static_cast<int>(width);

    uint32_t effSidebar = getSidebarWidth();
    uint32_t effToolbar = getToolbarHeight();
    uint32_t pluginWidth = width;
    uint32_t pluginHeight = height > effToolbar ? height - effToolbar : height;
    if (m_sidebarEnabled && pluginWidth > effSidebar) {
        pluginWidth -= effSidebar;
    }

    // Reposition the plugin's child window to account for sidebar + toolbar offset
    repositionChildHwnd(pluginWidth, pluginHeight);
}

std::pair<uint32_t, uint32_t> SdlWindow::repositionChildHwnd(uint32_t pluginW, uint32_t pluginH) {
    if (!m_window || !m_sidebarEnabled) return {pluginW, pluginH};

#ifdef _WIN32
    HWND parentHwnd = static_cast<HWND>(getNativeHandle());
    HWND child = GetWindow(parentHwnd, GW_CHILD);
    if (child) {
        int sidebarW = static_cast<int>(getSidebarWidth());
        int toolbarH = static_cast<int>(getToolbarHeight());
        SetWindowPos(child, nullptr, sidebarW, toolbarH,
                     static_cast<int>(pluginW), static_cast<int>(pluginH),
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    return {pluginW, pluginH};
#elif defined(__linux__)
    // With the container sub-window approach, just resize the container.
    // The plugin's child is inside the container at (0,0) — no repositioning needed.
    if (!m_x11Display || !m_pluginContainer) return {pluginW, pluginH};

    int sidebarW = static_cast<int>(getSidebarWidth());
    int toolbarH = static_cast<int>(getToolbarHeight());

    XMoveResizeWindow(static_cast<Display*>(m_x11Display),
                      static_cast<Window>(m_pluginContainer),
                      sidebarW, toolbarH, pluginW, pluginH);
    XFlush(static_cast<Display*>(m_x11Display));

    spdlog::debug("repositionChildHwnd: container at ({},{}) {}x{}", sidebarW, toolbarH, pluginW, pluginH);
    return {pluginW, pluginH};
#else
    (void)pluginW;
    (void)pluginH;
    return {pluginW, pluginH};
#endif
}

void SdlWindow::toggleSidebar(bool collapse) {
    if (!m_window || !m_sidebarEnabled) return;

    uint32_t oldEffective = getSidebarWidth();
    m_sidebarCollapsed = collapse;
    uint32_t newEffective = getSidebarWidth();

    int delta = static_cast<int>(newEffective) - static_cast<int>(oldEffective);

    // Get current window size and position
    int winW = 0, winH = 0;
    SDL_GetWindowSize(m_window, &winW, &winH);
    int winX = 0, winY = 0;
    SDL_GetWindowPosition(m_window, &winX, &winY);

    // Resize the OS window: grow/shrink by the sidebar delta
    int newWinW = winW + delta;
    if (newWinW < 200) newWinW = 200;

    // Shift the window position so the plugin content stays in the same screen location
    int newWinX = winX - delta;

    // CRITICAL: Update min/max constraints BEFORE resizing.
    // setMinimumSize/setMaximumSize were called during plugin init with the old
    // (collapsed) sidebar width baked in. If we don't adjust them, the OS will
    // enforce the old max constraint and block the window from growing.
    {
        int curMinW = 0, curMinH = 0;
        SDL_GetWindowMinimumSize(m_window, &curMinW, &curMinH);
        if (curMinW > 0) {
            SDL_SetWindowMinimumSize(m_window, curMinW + delta, curMinH);
        }
        int curMaxW = 0, curMaxH = 0;
        SDL_GetWindowMaximumSize(m_window, &curMaxW, &curMaxH);
        if (curMaxW > 0) {
            SDL_SetWindowMaximumSize(m_window, curMaxW + delta, curMaxH);
        }
    }

    // CRITICAL: Update tracking state BEFORE touching the window.
    // SDL_SetWindowSize fires SDL_EVENT_WINDOW_RESIZED synchronously via our
    // event watcher, which calls handleResize(). If m_prevWinX/m_prevWinW are
    // stale, handleResize() falsely detects a left-edge drag and absorbs the
    // sidebar width delta into m_sidebarWidth — shrinking the plugin area.
    m_prevWinX = newWinX;
    m_prevWinW = newWinW;

    // Guard so handleResize() skips left-edge detection entirely during toggle
    m_inProgrammaticResize = true;

    SDL_SetWindowPosition(m_window, newWinX, winY);
    SDL_SetWindowSize(m_window, newWinW, winH);

    m_inProgrammaticResize = false;

    // Trigger resize callback so plugin host updates the child HWND X-offset
    // Plugin width stays the same: (winW + delta) - newEffective == winW - oldEffective
    handleResize(static_cast<uint32_t>(newWinW), static_cast<uint32_t>(winH));

    spdlog::info("Sidebar toggled: collapsed={}, effective={}->{}px, window={}->{}px",
                 collapse, oldEffective, newEffective, winW, newWinW);
}

void SdlWindow::requestClose() {
    m_closeRequested.store(true, std::memory_order_relaxed);
    // Push a quit event to wake up pollEvents() if blocking
    SDL_Event event{};
    event.type = SDL_EVENT_QUIT;
    event.common.timestamp = 0;
    SDL_PushEvent(&event);
}

void SdlWindow::getSize(uint32_t& width, uint32_t& height) const {
    if (m_window) {
        int w = 0, h = 0;
        SDL_GetWindowSize(m_window, &w, &h);
        width = static_cast<uint32_t>(w);
        height = static_cast<uint32_t>(h);
        // Return plugin area, not total
        if (m_sidebarEnabled) {
            uint32_t effSidebar = getSidebarWidth();
            if (width > effSidebar) {
                width -= effSidebar;
            }
            uint32_t effToolbar = getToolbarHeight();
            if (height > effToolbar) {
                height -= effToolbar;
            }
        }
    }
}

void SdlWindow::setPresets(const rps::v1::PresetList& presets) {
    m_presets = presets;
    m_selectedPresetIndex = -1;
    std::memset(m_presetFilter, 0, sizeof(m_presetFilter));
    spdlog::info("SdlWindow: {} presets loaded into sidebar", m_presets.presets_size());
}

void SdlWindow::setPresetSelectedCallback(PresetSelectedCallback cb) {
    m_presetSelectedCb = std::move(cb);
}

void SdlWindow::setToolbarCallbacks(ToolbarCallbacks cb) {
    m_toolbarCallbacks = std::move(cb);
}

bool SdlWindow::hasPluginChild() const {
#ifdef __linux__
    return m_pluginContainer != 0;
#elif defined(_WIN32)
    if (!m_window) return false;
    SDL_PropertiesID props = SDL_GetWindowProperties(m_window);
    if (!props) return false;
    void* hwndPtr = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (!hwndPtr) return false;
    HWND parentHwnd = static_cast<HWND>(hwndPtr);
    return GetWindow(parentHwnd, GW_CHILD) != nullptr;
#else
    return m_window != nullptr; // Fallback for macOS
#endif
}

} // namespace rps::gui
