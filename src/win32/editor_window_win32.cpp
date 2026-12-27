// Windows editor: a WS_CHILD root window inside the host's parent HWND with two children: the
// Dear ImGui surface (Direct3D 11 swap chain, one ImGui context per plugin instance) and an empty
// container the hosted plugin's editor opens in. Frames are driven by a WM_TIMER on the host's UI
// thread.

#include "../editor_ui.h"
#include "../editor_window.h"
#include "../chameleon_plugin.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandlerEx(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, ImGuiIO& io);

namespace scc
{

namespace
{

constexpr UINT_PTR kFrameTimer = 1;
constexpr UINT kFrameIntervalMs = 16;

HINSTANCE ThisModule()
{
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ThisModule), &m);
    return m;
}

std::string WideToUtf8(const wchar_t* w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

/// Makes a context current for a scope and restores the previous one (other plugins may use ImGui too).
struct ContextScope
{
    ImGuiContext* prev;
    explicit ContextScope(ImGuiContext* ctx) : prev(ImGui::GetCurrentContext()) { ImGui::SetCurrentContext(ctx); }
    ~ContextScope() { ImGui::SetCurrentContext(prev); }
};

class EditorWindowWin32 final : public EditorWindow
{
public:
    EditorWindowWin32(ChameleonPlugin& plugin, uint32_t width, uint32_t height, double scale)
        : m_plugin(plugin), m_width(width), m_height(height), m_scale(float(scale))
    {
    }

    ~EditorWindowWin32() override { Destroy(); }

    bool SetParent(const clap_window* window) override
    {
        if (!window || !window->win32) return false;
        if (m_root)
        {
            ::SetParent(m_root, static_cast<HWND>(window->win32));
            return true;
        }
        if (!RegisterWindowClass()) return false;
        m_root = CreateWindowExW(0, PlainClassName(), L"SampleCloud Chameleon", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0,
                                 int(m_width), int(m_height), static_cast<HWND>(window->win32), nullptr, ThisModule(), nullptr);
        if (!m_root) return false;
        // the hosted plugin's editor goes in here
        m_container = CreateWindowExW(0, PlainClassName(), L"Plugin", WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0, int(m_width),
                                      int(m_height), m_root, nullptr, ThisModule(), nullptr);
        m_hwnd = CreateWindowExW(0, ClassName(), L"SampleCloud Chameleon", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0,
                                 int(m_width), int(m_height), m_root, nullptr, ThisModule(), this);
        if (!m_hwnd || !m_container)
        {
            Destroy();
            return false;
        }
        if (!CreateDevice())
        {
            Destroy();
            return false;
        }

        m_ctx = ImGui::CreateContext();
        {
            ContextScope scope(m_ctx);
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = nullptr; // never write imgui.ini into the host's working directory
            io.LogFilename = nullptr;
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
            ImGui_ImplWin32_Init(m_hwnd);
            ImGui_ImplDX11_Init(m_device, m_context);
            m_ui = std::make_unique<EditorUi>(m_plugin, m_hwnd);
            m_ui->SetupFontsAndStyle(m_scale);
        }
        DragAcceptFiles(m_hwnd, TRUE);
        SetTimer(m_hwnd, kFrameTimer, kFrameIntervalMs, nullptr);
        HookKeys(true);
        Layout();
        return true;
    }

    void* HostedParent() override { return m_container; }

    void Layout() override
    {
        if (!m_root) return;
        RECT rc{};
        GetClientRect(m_root, &rc);
        const int w = rc.right - rc.left, h = rc.bottom - rc.top;
        auto* hosted = m_plugin.Hosted();
        // a popup open over the synth's editor takes the whole area until it closes
        m_overlay = m_ui && m_ui->WantsOverlay();
        const bool pluginView = m_plugin.CurrentView() == ChameleonPlugin::View::Plugin && hosted && hosted->EditorOpen() && !m_overlay;
        const int bar = std::min(h, int(m_plugin.BarHeight()));
        if (pluginView)
        {
            SetWindowPos(m_hwnd, nullptr, 0, 0, w, bar, SWP_NOZORDER | SWP_NOACTIVATE);
            SetWindowPos(m_container, nullptr, 0, bar, w, std::max(1, h - bar), SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        else
        {
            ShowWindow(m_container, SW_HIDE);
            SetWindowPos(m_hwnd, nullptr, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    void SetSize(uint32_t width, uint32_t height) override
    {
        m_width = width;
        m_height = height;
        if (m_root) SetWindowPos(m_root, nullptr, 0, 0, int(width), int(height), SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
        Layout();
    }

    void SetScale(double scale) override
    {
        if (float(scale) == m_scale) return;
        m_scale = float(scale);
        m_fontsDirty = true;
    }

    void Show(bool visible) override
    {
        if (m_root) ShowWindow(m_root, visible ? SW_SHOWNA : SW_HIDE);
    }

private:
    static const wchar_t* ClassName()
    {
        // Unique per module: the .clap and the .vst3 build may be loaded into one process.
        static wchar_t name[64] = {};
        if (!name[0]) std::swprintf(name, 64, L"SampleCloudChameleonUi_%p", static_cast<void*>(ThisModule()));
        return name;
    }

    static const wchar_t* PlainClassName()
    {
        static wchar_t name[64] = {};
        if (!name[0]) std::swprintf(name, 64, L"SampleCloudChameleonBox_%p", static_cast<void*>(ThisModule()));
        return name;
    }

    static int& ClassRefs()
    {
        static int refs = 0;
        return refs;
    }

    bool RegisterWindowClass()
    {
        if (ClassRefs() == 0)
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.style = CS_DBLCLKS | CS_OWNDC;
            wc.lpfnWndProc = &EditorWindowWin32::WndProc;
            wc.hInstance = ThisModule();
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            wc.lpszClassName = ClassName();
            if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
            // the root and the container: plain windows with the editor's background
            WNDCLASSEXW box{};
            box.cbSize = sizeof(box);
            box.lpfnWndProc = &DefWindowProcW;
            box.hInstance = ThisModule();
            box.hCursor = LoadCursor(nullptr, IDC_ARROW);
            box.hbrBackground = CreateSolidBrush(RGB(13, 16, 21));
            box.lpszClassName = PlainClassName();
            if (!RegisterClassExW(&box) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
        }
        ClassRefs()++;
        m_classRegistered = true;
        return true;
    }

    void Destroy()
    {
        HookKeys(false);
        GuardKeys(false);
        if (m_hwnd) KillTimer(m_hwnd, kFrameTimer);
        if (m_ctx)
        {
            ContextScope scope(m_ctx);
            m_ui.reset();
            ImGui_ImplDX11_Shutdown();
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext(m_ctx);
            scope.prev = (scope.prev == m_ctx) ? nullptr : scope.prev;
            m_ctx = nullptr;
        }
        DestroyDevice();
        if (m_hwnd)
        {
            SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, 0);
            DestroyWindow(m_hwnd);
            m_hwnd = nullptr;
        }
        if (m_root)
        {
            DestroyWindow(m_root); // and the container
            m_root = m_container = nullptr;
        }
        if (m_classRegistered)
        {
            m_classRegistered = false;
            if (--ClassRefs() == 0)
            {
                UnregisterClassW(ClassName(), ThisModule());
                UnregisterClassW(PlainClassName(), ThisModule());
            }
        }
    }

    bool CreateDevice()
    {
        RECT rc{};
        GetClientRect(m_hwnd, &rc);
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 2;
        sd.BufferDesc.Width = UINT(std::max<LONG>(rc.right - rc.left, 1));
        sd.BufferDesc.Height = UINT(std::max<LONG>(rc.bottom - rc.top, 1));
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = m_hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
        D3D_FEATURE_LEVEL got{};
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &m_swapChain,
                                                   &m_device, &got, &m_context);
        if (FAILED(hr))
            hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &m_swapChain, &m_device,
                                               &got, &m_context);
        if (FAILED(hr)) return false;
        CreateRenderTarget();
        return true;
    }

    void CreateRenderTarget()
    {
        ID3D11Texture2D* back = nullptr;
        m_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
        if (back)
        {
            m_device->CreateRenderTargetView(back, nullptr, &m_rtv);
            back->Release();
        }
    }

    void ReleaseRenderTarget()
    {
        if (m_rtv)
        {
            m_rtv->Release();
            m_rtv = nullptr;
        }
    }

    void DestroyDevice()
    {
        ReleaseRenderTarget();
        if (m_swapChain) { m_swapChain->Release(); m_swapChain = nullptr; }
        if (m_context) { m_context->Release(); m_context = nullptr; }
        if (m_device) { m_device->Release(); m_device = nullptr; }
    }

    void Resize(UINT w, UINT h)
    {
        if (!m_swapChain || w == 0 || h == 0) return;
        ReleaseRenderTarget();
        m_swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
        CreateRenderTarget();
    }

    void RenderFrame()
    {
        if (m_inFrame || !m_ctx || !m_rtv) return; // no re-entrancy from modal loops (file dialog)
        m_inFrame = true;
        bool typing = false;
        {
            ContextScope scope(m_ctx);
            if (m_fontsDirty)
            {
                m_fontsDirty = false;
                m_ui->SetupFontsAndStyle(m_scale);
                ImGui_ImplDX11_InvalidateDeviceObjects();
            }
            else if (m_ui->TakeTextureDirty())
                ImGui_ImplDX11_InvalidateDeviceObjects(); // the atlas got new pixels (a cover): upload it again
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            m_ui->Frame();
            ImGui::Render();
            typing = ImGui::GetIO().WantTextInput;
            const float clear[4] = {0.051f, 0.063f, 0.082f, 1.0f};
            m_context->OMSetRenderTargets(1, &m_rtv, nullptr);
            m_context->ClearRenderTargetView(m_rtv, clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            MaybeSaveScreenshot();
            m_swapChain->Present(0, 0); // no vsync wait: never block the host's UI thread
            m_ui->RunDeferredActions();
        }
        m_inFrame = false;
        GuardKeys(typing);
        if (m_ui->WantsOverlay() != m_overlay) Layout();
    }

    /// Development aid: SCC_EDITOR_SCREENSHOT=file.bmp saves a frame from the back buffer (the 90th,
    /// or SCC_EDITOR_SCREENSHOT_FRAME), which works where a screen capture does not (locked screen).
    void MaybeSaveScreenshot()
    {
        const wchar_t* at = _wgetenv(L"SCC_EDITOR_SCREENSHOT_FRAME");
        if (++m_frames != (at && *at ? _wtoi(at) : 90)) return;
        const wchar_t* path = _wgetenv(L"SCC_EDITOR_SCREENSHOT");
        if (!path || !*path) return;
        ID3D11Texture2D* back = nullptr;
        m_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
        if (!back) return;
        D3D11_TEXTURE2D_DESC desc{};
        back->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        if (SUCCEEDED(m_device->CreateTexture2D(&desc, nullptr, &staging)))
        {
            m_context->CopyResource(staging, back);
            D3D11_MAPPED_SUBRESOURCE map{};
            if (SUCCEEDED(m_context->Map(staging, 0, D3D11_MAP_READ, 0, &map)))
            {
                const int w = int(desc.Width), h = int(desc.Height);
                const int stride = (w * 3 + 3) & ~3;
                std::vector<char> pixels(size_t(stride) * size_t(h));
                for (int y = 0; y < h; ++y) // RGBA top-down -> BGR bottom-up
                {
                    const auto* src = static_cast<const unsigned char*>(map.pData) + size_t(y) * map.RowPitch;
                    char* dst = pixels.data() + size_t(h - 1 - y) * size_t(stride);
                    for (int x = 0; x < w; ++x)
                    {
                        dst[x * 3 + 0] = char(src[x * 4 + 2]);
                        dst[x * 3 + 1] = char(src[x * 4 + 1]);
                        dst[x * 3 + 2] = char(src[x * 4 + 0]);
                    }
                }
                m_context->Unmap(staging, 0);
                BITMAPINFOHEADER bi{};
                bi.biSize = sizeof(bi);
                bi.biWidth = w;
                bi.biHeight = h;
                bi.biPlanes = 1;
                bi.biBitCount = 24;
                bi.biCompression = BI_RGB;
                BITMAPFILEHEADER fh{};
                fh.bfType = 0x4D42;
                fh.bfOffBits = sizeof(fh) + sizeof(bi);
                fh.bfSize = DWORD(fh.bfOffBits + pixels.size());
                std::ofstream f(path, std::ios::binary);
                f.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
                f.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
                f.write(pixels.data(), std::streamsize(pixels.size()));
            }
            staging->Release();
        }
        back->Release();
    }

    // Some hosts (SAVIHost, and others built on MFC) take the keys out of their message loop before
    // they reach the window with the focus: they offer them to the VST3 view, which clap-wrapper
    // declines, and drop them. While a text field is being edited, a message hook on this thread
    // picks the keys meant for this window up first, translates and dispatches them here, and
    // leaves the host an empty message. Other keys (the host's shortcuts, its PC keyboard) pass.
    void HookKeys(bool on)
    {
        static thread_local HHOOK hook = nullptr;
        static thread_local int users = 0;
        if (on == m_hooked) return;
        m_hooked = on;
        if (on && users++ == 0) hook = SetWindowsHookExW(WH_GETMESSAGE, &KeyHook, nullptr, GetCurrentThreadId());
        if (!on && --users == 0 && hook)
        {
            UnhookWindowsHookEx(hook);
            hook = nullptr;
        }
    }

    bool TakesKey(const MSG& m)
    {
        if (!m_ctx) return false;
        bool typing = false;
        {
            ContextScope scope(m_ctx);
            typing = ImGui::GetIO().WantTextInput;
        }
        const size_t vk = size_t(m.wParam & 0xFF);
        switch (m.message)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            m_keysTaken[vk] = typing; // its key up comes here too
            return typing;
        case WM_KEYUP:
        case WM_SYSKEYUP:
        {
            const bool taken = m_keysTaken[vk];
            m_keysTaken[vk] = false;
            return taken;
        }
        default: return typing; // WM_CHAR and the like
        }
    }

    // Some hosts (Basement 0.18) run their shortcuts from a keyboard hook: Space, Escape and the like
    // go to the transport even while a text field here has the focus. While a field is being edited,
    // a keyboard hook installed after the host's, and so called before it, lets the keys meant for
    // this window through to it without handing them on to the host's hook.
    void GuardKeys(bool on)
    {
        static thread_local HHOOK hook = nullptr;
        static thread_local int users = 0;
        if (on == m_guarding) return;
        m_guarding = on;
        if (on)
        {
            users++;
            // a fresh hook each time typing starts: it is then the newest, ahead of any the host added
            if (hook) UnhookWindowsHookEx(hook);
            hook = SetWindowsHookExW(WH_KEYBOARD, &GuardHook, nullptr, GetCurrentThreadId());
        }
        else
        {
            std::fill(std::begin(m_keysGuarded), std::end(m_keysGuarded), false);
            if (--users == 0 && hook)
            {
                UnhookWindowsHookEx(hook);
                hook = nullptr;
            }
        }
    }

    bool GuardsKey(WPARAM vk, bool up)
    {
        const size_t k = size_t(vk & 0xFF);
        if (up)
        {
            const bool guarded = m_keysGuarded[k];
            m_keysGuarded[k] = false;
            return guarded;
        }
        bool typing = false;
        if (m_ctx)
        {
            ContextScope scope(m_ctx);
            typing = ImGui::GetIO().WantTextInput;
        }
        m_keysGuarded[k] = typing; // its key up is kept from the host too
        return typing;
    }

    static LRESULT CALLBACK GuardHook(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code == HC_ACTION)
        {
            HWND focus = GetFocus();
            if (focus && GetWindowLongPtrW(focus, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&WndProc))
            {
                auto* self = reinterpret_cast<EditorWindowWin32*>(GetWindowLongPtrW(focus, GWLP_USERDATA));
                if (self && self->GuardsKey(wParam, (lParam & 0x80000000) != 0))
                    return 0; // on to the window; the rest of the chain never sees it
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    static LRESULT CALLBACK KeyHook(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code == HC_ACTION && wParam == PM_REMOVE)
        {
            MSG* m = reinterpret_cast<MSG*>(lParam);
            if (m->message >= WM_KEYFIRST && m->message <= WM_KEYLAST && m->hwnd &&
                GetWindowLongPtrW(m->hwnd, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&WndProc))
            {
                auto* self = reinterpret_cast<EditorWindowWin32*>(GetWindowLongPtrW(m->hwnd, GWLP_USERDATA));
                if (self && self->TakesKey(*m))
                {
                    TranslateMessage(m); // posts the WM_CHAR, which comes back through here
                    DispatchMessageW(m);
                    m->message = WM_NULL;
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<EditorWindowWin32*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        if (self->m_ctx)
        {
            ContextScope scope(self->m_ctx);
            // Alt may have gone down while the host had the keyboard: a click carries its state now
            if (msg == WM_LBUTTONDOWN) ImGui::GetIO().AddKeyEvent(ImGuiMod_Alt, GetKeyState(VK_MENU) < 0);
            if (ImGui_ImplWin32_WndProcHandlerEx(hwnd, msg, wParam, lParam, ImGui::GetIO())) return 1;
        }

        switch (msg)
        {
        case WM_TIMER:
            if (wParam == kFrameTimer) self->RenderFrame();
            return 0;
        case WM_SIZE: self->Resize(LOWORD(lParam), HIWORD(lParam)); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_GETDLGCODE: return DLGC_WANTALLKEYS | DLGC_WANTCHARS; // keep keys away from host dialogs
        case WM_MOUSEACTIVATE:
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
            if (GetFocus() != hwnd) SetFocus(hwnd); // keyboard input for text fields
            break;
        case WM_DROPFILES:
        {
            auto drop = reinterpret_cast<HDROP>(wParam);
            const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < n && self->m_ui; ++i)
            {
                wchar_t path[MAX_PATH * 4];
                if (DragQueryFileW(drop, i, path, UINT(std::size(path))))
                {
                    self->m_ui->OnFileDropped(WideToUtf8(path));
                    break; // one preset at a time
                }
            }
            DragFinish(drop);
            return 0;
        }
        default: break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    ChameleonPlugin& m_plugin;
    uint32_t m_width, m_height;
    float m_scale;
    bool m_fontsDirty = false;
    bool m_inFrame = false;
    bool m_overlay = false; ///< the window covers the synth's editor while a popup is open
    int m_frames = 0;
    bool m_classRegistered = false;

    HWND m_root = nullptr;      ///< child of the host's window
    HWND m_container = nullptr; ///< the hosted editor's parent
    HWND m_hwnd = nullptr;      ///< the ImGui surface
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    IDXGISwapChain* m_swapChain = nullptr;
    ID3D11RenderTargetView* m_rtv = nullptr;
    ImGuiContext* m_ctx = nullptr;
    bool m_hooked = false;
    bool m_keysTaken[256] = {}; ///< keys whose key down the hook took from the host
    bool m_guarding = false;
    bool m_keysGuarded[256] = {}; ///< keys whose key down was kept from the host's keyboard hook
    std::unique_ptr<EditorUi> m_ui;
};

} // namespace

const char* EditorWindow::PlatformApi() { return CLAP_WINDOW_API_WIN32; }
bool EditorWindow::UsesPhysicalPixels() { return true; }

std::unique_ptr<EditorWindow> EditorWindow::Create(ChameleonPlugin& plugin, uint32_t width, uint32_t height, double scale)
{
    return std::make_unique<EditorWindowWin32>(plugin, width, height, scale);
}

} // namespace scc
