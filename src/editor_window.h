#pragma once
// EditorWindow: the platform part of Chameleon's GUI. A child window in the host's window holds two
// children: the Dear ImGui surface (the top bar, and the preset browser in the Browse view) and an
// empty container the hosted plugin opens its own editor in (the Plugin view).
//
// Implementations: win32/editor_window_win32.cpp (Win32 + D3D11); other platforms come later.

#include <clap/clap.h>

#include <cstdint>
#include <memory>

namespace scc
{

class ChameleonPlugin;

class EditorWindow
{
public:
    /// Default and minimum size of the Browse view in logical pixels (times the GUI scale).
    static constexpr uint32_t kDefaultWidth = 940;
    static constexpr uint32_t kDefaultHeight = 600;
    static constexpr uint32_t kMinWidth = 640;
    static constexpr uint32_t kMinHeight = 400;
    /// Height of the top bar, logical pixels.
    static constexpr uint32_t kBarHeight = 44;

    /// The CLAP window API of this platform, or nullptr if there is no editor here yet.
    static const char* PlatformApi();
    /// True if CLAP sizes are physical pixels on this platform (win32, x11).
    static bool UsesPhysicalPixels();
    static std::unique_ptr<EditorWindow> Create(ChameleonPlugin& plugin, uint32_t width, uint32_t height, double scale);

    virtual ~EditorWindow() = default;
    virtual bool SetParent(const clap_window* window) = 0;
    virtual void SetSize(uint32_t width, uint32_t height) = 0;
    virtual void SetScale(double scale) = 0;
    virtual void Show(bool visible) = 0;
    /// The native window the hosted editor goes into (HWND); nullptr before SetParent.
    virtual void* HostedParent() = 0;
    /// Places the surfaces for the plugin's current view: the bar over the hosted editor, or the
    /// browser over everything.
    virtual void Layout() = 0;
};

} // namespace scc
