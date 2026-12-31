// macOS editor: a root NSView inside the host's parent view with two subviews: the Dear ImGui surface
// (a CAMetalLayer drawn by imgui_impl_metal, one ImGui context per plugin instance) and an empty
// container the hosted plugin's editor opens in. Frames are driven by an NSTimer on the main thread.
//
// Input is handled by the view itself, not by imgui_impl_osx: that backend installs an app-wide
// NSEvent monitor that feeds every event of the host into whichever ImGui context happens to be
// current, which is wrong (and a crash when none is) inside a host with several plugin windows.
//
// Sizes from CLAP are logical points on macOS. The UI is laid out in points (scale 1); Retina comes
// from the backing scale: the drawable is in pixels and the fonts are rasterized at that density.

#include "../editor_ui.h"
#include "../editor_window.h"
#include "../chameleon_plugin.h"

#include <imgui.h>
#include <imgui_impl_metal.h>

#import <Carbon/Carbon.h> // kVK_* virtual key codes
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#if !__has_feature(objc_arc)
#error "editor_window_mac.mm needs ARC (-fobjc-arc)"
#endif

// Objective-C class names are process-wide: the .clap and the .vst3 (or another version of this
// plugin) can be loaded into one host, so the class name carries a suffix (CMake: the version).
#ifndef SCC_OBJC_SUFFIX
#define SCC_OBJC_SUFFIX _dev
#endif
#define SCC_OBJC_CAT2(a, b) a##b
#define SCC_OBJC_CAT(a, b) SCC_OBJC_CAT2(a, b)
#define SCCEditorView SCC_OBJC_CAT(SCCEditorView_, SCC_OBJC_SUFFIX)
#define SCCBoxView SCC_OBJC_CAT(SCCBoxView_, SCC_OBJC_SUFFIX)

namespace scc
{
class EditorWindowMac;
}

@interface SCCEditorView : NSView <NSTextInputClient, NSDraggingDestination, NSDraggingSource>
{
@public
    scc::EditorWindowMac* owner; ///< cleared by the owner before it goes away
}
- (instancetype)initWithFrame:(NSRect)frame device:(id<MTLDevice>)device framebufferOnly:(BOOL)framebufferOnly;
- (BOOL)dragFileOut:(NSString*)path ended:(std::function<void()>)ended;
@end

/// The root view and the hosted editor's container: flipped (top-left origin), the editor's background.
@interface SCCBoxView : NSView
@end

namespace scc
{

namespace
{

constexpr double kFrameInterval = 1.0 / 60.0;

/// Makes a context current for a scope and restores the previous one (other plugins may use ImGui too).
struct ContextScope
{
    ImGuiContext* prev;
    explicit ContextScope(ImGuiContext* ctx) : prev(ImGui::GetCurrentContext()) { ImGui::SetCurrentContext(ctx); }
    ~ContextScope() { ImGui::SetCurrentContext(prev); }
};

ImGuiKey KeyCodeToImGuiKey(unsigned short code)
{
    switch (code)
    {
    case kVK_ANSI_A: return ImGuiKey_A;
    case kVK_ANSI_B: return ImGuiKey_B;
    case kVK_ANSI_C: return ImGuiKey_C;
    case kVK_ANSI_D: return ImGuiKey_D;
    case kVK_ANSI_E: return ImGuiKey_E;
    case kVK_ANSI_F: return ImGuiKey_F;
    case kVK_ANSI_G: return ImGuiKey_G;
    case kVK_ANSI_H: return ImGuiKey_H;
    case kVK_ANSI_I: return ImGuiKey_I;
    case kVK_ANSI_J: return ImGuiKey_J;
    case kVK_ANSI_K: return ImGuiKey_K;
    case kVK_ANSI_L: return ImGuiKey_L;
    case kVK_ANSI_M: return ImGuiKey_M;
    case kVK_ANSI_N: return ImGuiKey_N;
    case kVK_ANSI_O: return ImGuiKey_O;
    case kVK_ANSI_P: return ImGuiKey_P;
    case kVK_ANSI_Q: return ImGuiKey_Q;
    case kVK_ANSI_R: return ImGuiKey_R;
    case kVK_ANSI_S: return ImGuiKey_S;
    case kVK_ANSI_T: return ImGuiKey_T;
    case kVK_ANSI_U: return ImGuiKey_U;
    case kVK_ANSI_V: return ImGuiKey_V;
    case kVK_ANSI_W: return ImGuiKey_W;
    case kVK_ANSI_X: return ImGuiKey_X;
    case kVK_ANSI_Y: return ImGuiKey_Y;
    case kVK_ANSI_Z: return ImGuiKey_Z;
    case kVK_ANSI_0: return ImGuiKey_0;
    case kVK_ANSI_1: return ImGuiKey_1;
    case kVK_ANSI_2: return ImGuiKey_2;
    case kVK_ANSI_3: return ImGuiKey_3;
    case kVK_ANSI_4: return ImGuiKey_4;
    case kVK_ANSI_5: return ImGuiKey_5;
    case kVK_ANSI_6: return ImGuiKey_6;
    case kVK_ANSI_7: return ImGuiKey_7;
    case kVK_ANSI_8: return ImGuiKey_8;
    case kVK_ANSI_9: return ImGuiKey_9;
    case kVK_ANSI_Equal: return ImGuiKey_Equal;
    case kVK_ANSI_Minus: return ImGuiKey_Minus;
    case kVK_ANSI_LeftBracket: return ImGuiKey_LeftBracket;
    case kVK_ANSI_RightBracket: return ImGuiKey_RightBracket;
    case kVK_ANSI_Quote: return ImGuiKey_Apostrophe;
    case kVK_ANSI_Semicolon: return ImGuiKey_Semicolon;
    case kVK_ANSI_Backslash: return ImGuiKey_Backslash;
    case kVK_ANSI_Comma: return ImGuiKey_Comma;
    case kVK_ANSI_Slash: return ImGuiKey_Slash;
    case kVK_ANSI_Period: return ImGuiKey_Period;
    case kVK_ANSI_Grave: return ImGuiKey_GraveAccent;
    case kVK_ANSI_KeypadDecimal: return ImGuiKey_KeypadDecimal;
    case kVK_ANSI_KeypadMultiply: return ImGuiKey_KeypadMultiply;
    case kVK_ANSI_KeypadPlus: return ImGuiKey_KeypadAdd;
    case kVK_ANSI_KeypadClear: return ImGuiKey_NumLock;
    case kVK_ANSI_KeypadDivide: return ImGuiKey_KeypadDivide;
    case kVK_ANSI_KeypadEnter: return ImGuiKey_KeypadEnter;
    case kVK_ANSI_KeypadMinus: return ImGuiKey_KeypadSubtract;
    case kVK_ANSI_KeypadEquals: return ImGuiKey_KeypadEqual;
    case kVK_ANSI_Keypad0: return ImGuiKey_Keypad0;
    case kVK_ANSI_Keypad1: return ImGuiKey_Keypad1;
    case kVK_ANSI_Keypad2: return ImGuiKey_Keypad2;
    case kVK_ANSI_Keypad3: return ImGuiKey_Keypad3;
    case kVK_ANSI_Keypad4: return ImGuiKey_Keypad4;
    case kVK_ANSI_Keypad5: return ImGuiKey_Keypad5;
    case kVK_ANSI_Keypad6: return ImGuiKey_Keypad6;
    case kVK_ANSI_Keypad7: return ImGuiKey_Keypad7;
    case kVK_ANSI_Keypad8: return ImGuiKey_Keypad8;
    case kVK_ANSI_Keypad9: return ImGuiKey_Keypad9;
    case kVK_Return: return ImGuiKey_Enter;
    case kVK_Tab: return ImGuiKey_Tab;
    case kVK_Space: return ImGuiKey_Space;
    case kVK_Delete: return ImGuiKey_Backspace;
    case kVK_ForwardDelete: return ImGuiKey_Delete;
    case kVK_Escape: return ImGuiKey_Escape;
    case kVK_CapsLock: return ImGuiKey_CapsLock;
    case kVK_Control: return ImGuiKey_LeftCtrl;
    case kVK_Shift: return ImGuiKey_LeftShift;
    case kVK_Option: return ImGuiKey_LeftAlt;
    case kVK_Command: return ImGuiKey_LeftSuper;
    case kVK_RightControl: return ImGuiKey_RightCtrl;
    case kVK_RightShift: return ImGuiKey_RightShift;
    case kVK_RightOption: return ImGuiKey_RightAlt;
    case kVK_RightCommand: return ImGuiKey_RightSuper;
    case kVK_F1: return ImGuiKey_F1;
    case kVK_F2: return ImGuiKey_F2;
    case kVK_F3: return ImGuiKey_F3;
    case kVK_F4: return ImGuiKey_F4;
    case kVK_F5: return ImGuiKey_F5;
    case kVK_F6: return ImGuiKey_F6;
    case kVK_F7: return ImGuiKey_F7;
    case kVK_F8: return ImGuiKey_F8;
    case kVK_F9: return ImGuiKey_F9;
    case kVK_F10: return ImGuiKey_F10;
    case kVK_F11: return ImGuiKey_F11;
    case kVK_F12: return ImGuiKey_F12;
    case kVK_Help: return ImGuiKey_Insert;
    case kVK_Home: return ImGuiKey_Home;
    case kVK_End: return ImGuiKey_End;
    case kVK_PageUp: return ImGuiKey_PageUp;
    case kVK_PageDown: return ImGuiKey_PageDown;
    case kVK_LeftArrow: return ImGuiKey_LeftArrow;
    case kVK_RightArrow: return ImGuiKey_RightArrow;
    case kVK_UpArrow: return ImGuiKey_UpArrow;
    case kVK_DownArrow: return ImGuiKey_DownArrow;
    default: return ImGuiKey_None;
    }
}

void AddModifiers(ImGuiIO& io, NSEventModifierFlags flags)
{
    io.AddKeyEvent(ImGuiMod_Shift, (flags & NSEventModifierFlagShift) != 0);
    io.AddKeyEvent(ImGuiMod_Ctrl, (flags & NSEventModifierFlagControl) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (flags & NSEventModifierFlagOption) != 0);
    io.AddKeyEvent(ImGuiMod_Super, (flags & NSEventModifierFlagCommand) != 0);
}

ImGuiMouseSource MouseSource(NSEvent* event)
{
    return event.subtype == NSEventSubtypeTabletPoint ? ImGuiMouseSource_Pen : ImGuiMouseSource_Mouse;
}

NSCursor* CursorFor(ImGuiMouseCursor c)
{
    switch (c)
    {
    case ImGuiMouseCursor_TextInput: return [NSCursor IBeamCursor];
    case ImGuiMouseCursor_ResizeAll: return [NSCursor closedHandCursor];
    case ImGuiMouseCursor_ResizeNS: return [NSCursor resizeUpDownCursor];
    case ImGuiMouseCursor_ResizeEW: return [NSCursor resizeLeftRightCursor];
    case ImGuiMouseCursor_Hand: return [NSCursor pointingHandCursor];
    case ImGuiMouseCursor_NotAllowed: return [NSCursor operationNotAllowedCursor];
    default: return [NSCursor arrowCursor];
    }
}

} // namespace

class EditorWindowMac final : public EditorWindow
{
public:
    EditorWindowMac(ChameleonPlugin& plugin, uint32_t width, uint32_t height, double scale)
        : m_plugin(plugin), m_width(width), m_height(height), m_scale(float(scale))
    {
    }

    ~EditorWindowMac() override { Destroy(); }

    bool SetParent(const clap_window* window) override
    {
        if (!window || !window->cocoa) return false;
        NSView* parent = (__bridge NSView*)window->cocoa;
        if (m_root)
        {
            [m_root removeFromSuperview];
            [parent addSubview:m_root];
            return true;
        }

        m_device = MTLCreateSystemDefaultDevice();
        if (!m_device) return false;
        m_queue = [m_device newCommandQueue];
        const NSRect frame = NSMakeRect(0, 0, m_width, m_height);
        m_root = [[SCCBoxView alloc] initWithFrame:frame];
        // the hosted plugin's editor goes in here
        m_container = [[SCCBoxView alloc] initWithFrame:frame];
        m_container.hidden = YES;
        const char* shot = std::getenv("SCC_EDITOR_SCREENSHOT");
        m_view = [[SCCEditorView alloc] initWithFrame:frame device:m_device framebufferOnly:!(shot && *shot)];
        m_view->owner = this;
        [m_root addSubview:m_container];
        [m_root addSubview:m_view];
        [parent addSubview:m_root];
        m_density = BackingScale();

        m_ctx = ImGui::CreateContext();
        {
            ContextScope scope(m_ctx);
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = nullptr; // never write imgui.ini into the host's working directory
            io.LogFilename = nullptr;
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
            io.BackendPlatformName = "scc_editor_mac";
            io.BackendPlatformUserData = this;
            io.BackendFlags |= ImGuiBackendFlags_HasMouseCursors;
            InstallPlatformCallbacks();
            ImGui_ImplMetal_Init(m_device);
            m_ui = std::make_unique<EditorUi>(m_plugin, (__bridge void*)m_view);
            RebuildFonts();
        }

        __weak SCCEditorView* weakView = m_view;
        m_timer = [NSTimer timerWithTimeInterval:kFrameInterval
                                         repeats:YES
                                           block:^(NSTimer* timer) {
                                             (void)timer;
                                             SCCEditorView* view = weakView;
                                             if (view && view->owner) view->owner->RenderFrame();
                                           }];
        // Common modes: keep drawing while the host tracks a menu or a live resize.
        [[NSRunLoop mainRunLoop] addTimer:m_timer forMode:NSRunLoopCommonModes];
        Layout();
        return true;
    }

    void* HostedParent() override { return (__bridge void*)m_container; }

    void Layout() override
    {
        if (!m_root) return;
        const NSSize size = m_root.bounds.size;
        auto* hosted = m_plugin.Hosted();
        // a popup open over the synth's editor takes the whole area until it closes
        m_overlay = m_ui && m_ui->WantsOverlay();
        const bool pluginView = m_plugin.CurrentView() == ChameleonPlugin::View::Plugin && hosted && hosted->EditorOpen() && !m_overlay;
        const CGFloat bar = std::min(size.height, CGFloat(m_plugin.BarHeight()));
        if (pluginView)
        {
            [m_view setFrame:NSMakeRect(0, 0, size.width, bar)];
            [m_container setFrame:NSMakeRect(0, bar, size.width, std::max<CGFloat>(1, size.height - bar))];
            m_container.hidden = NO;
        }
        else
        {
            m_container.hidden = YES;
            [m_view setFrame:NSMakeRect(0, 0, size.width, size.height)];
        }
    }

    void SetSize(uint32_t width, uint32_t height) override
    {
        m_width = width;
        m_height = height;
        if (m_root) [m_root setFrameSize:NSMakeSize(width, height)];
        Layout();
    }

    void SetScale(double scale) override
    {
        // Not called on macOS (the host scales cocoa views); kept for completeness.
        if (float(scale) == m_scale) return;
        m_scale = float(scale);
        m_fontsDirty = true;
    }

    void Show(bool visible) override
    {
        if (m_root) m_root.hidden = !visible;
    }

    // --- called by the view ---

    ImGuiContext* Context() const { return m_ctx; }
    void BackingChanged() { m_fontsDirty = true; }
    void FileDropped(const std::string& utf8Path)
    {
        if (!m_ctx || !m_ui) return;
        ContextScope scope(m_ctx);
        m_ui->OnFileDropped(utf8Path);
    }
    /// The text field caret, in view coordinates (for the input method's candidate window).
    NSRect ImeRect() const { return NSMakeRect(m_imePos.x, m_imePos.y, 0, m_imeLineHeight); }

    void RenderFrame()
    {
        if (m_inFrame || !m_ctx || !m_view) return; // no re-entrancy from modal loops (file dialog)
        NSWindow* window = m_view.window;
        if (!window || m_view.isHiddenOrHasHiddenAncestor) return;
        if (!(window.occlusionState & NSWindowOcclusionStateVisible)) return;
        m_inFrame = true;
        @autoreleasepool
        {
            ContextScope scope(m_ctx);
            const float density = BackingScale();
            if (density != m_density)
            {
                m_density = density;
                m_fontsDirty = true;
            }
            if (m_fontsDirty)
            {
                m_fontsDirty = false;
                RebuildFonts();
            }
            else if (m_ui->TakeTextureDirty())
            {
                // the atlas got new pixels (a cover): upload it again
                ImGui_ImplMetal_DestroyFontsTexture();
                ImGui_ImplMetal_CreateFontsTexture(m_device);
            }

            CAMetalLayer* layer = (CAMetalLayer*)m_view.layer;
            const NSSize size = m_view.bounds.size;
            const CGSize pixels = CGSizeMake(std::max(1.0, std::round(size.width * density)), std::max(1.0, std::round(size.height * density)));
            if (layer.contentsScale != density) layer.contentsScale = density;
            if (!CGSizeEqualToSize(layer.drawableSize, pixels)) layer.drawableSize = pixels;

            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (drawable)
            {
                MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = drawable.texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(0.051, 0.063, 0.082, 1.0);

                ImGuiIO& io = ImGui::GetIO();
                io.DisplaySize = ImVec2(float(size.width), float(size.height));
                io.DisplayFramebufferScale = ImVec2(density, density);
                const double now = CACurrentMediaTime();
                io.DeltaTime = m_time > 0.0 ? float(std::max(now - m_time, 1e-4)) : float(kFrameInterval);
                m_time = now;

                ImGui_ImplMetal_NewFrame(pass);
                ImGui::NewFrame();
                m_ui->Frame();
                ImGui::Render();
                UpdateCursor();

                id<MTLCommandBuffer> commands = [m_queue commandBuffer];
                id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
                ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), commands, encoder);
                [encoder endEncoding];
                id<MTLBuffer> shot = MaybeCaptureScreenshot(commands, drawable.texture);
                [commands presentDrawable:drawable];
                [commands commit];
                if (shot)
                {
                    [commands waitUntilCompleted];
                    SaveScreenshot(shot, int(drawable.texture.width), int(drawable.texture.height));
                }
                m_ui->RunDeferredActions();
            }
        }
        m_inFrame = false;
        if (m_ui->WantsOverlay() != m_overlay) Layout();
    }

private:
    float BackingScale() const
    {
        if (m_view && m_view.window) return float(m_view.window.backingScaleFactor);
        NSScreen* screen = [NSScreen mainScreen];
        return screen ? float(screen.backingScaleFactor) : 1.0f;
    }

    /// Fonts and style for the GUI scale, glyphs rasterized at the backing density (sharp on Retina).
    void RebuildFonts()
    {
        m_ui->SetupFontsAndStyle(m_scale, m_density);
        ImGui_ImplMetal_DestroyFontsTexture();
        ImGui_ImplMetal_CreateFontsTexture(m_device);
    }

    void InstallPlatformCallbacks()
    {
        ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
        pio.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
            NSString* s = text ? [NSString stringWithUTF8String:text] : nil;
            if (!s) return;
            NSPasteboard* pb = [NSPasteboard generalPasteboard];
            [pb clearContents];
            [pb setString:s forType:NSPasteboardTypeString];
        };
        pio.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* {
            static std::string text; // UI thread only
            NSString* s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
            if (!s) return nullptr;
            const char* utf8 = s.UTF8String;
            text = utf8 ? utf8 : "";
            return text.c_str();
        };
        pio.Platform_SetImeDataFn = [](ImGuiContext* ctx, ImGuiViewport*, ImGuiPlatformImeData* data) {
            ContextScope scope(ctx);
            auto* win = static_cast<EditorWindowMac*>(ImGui::GetIO().BackendPlatformUserData);
            if (!win || !data) return;
            win->m_imePos = data->InputPos;
            win->m_imeLineHeight = data->InputLineHeight;
        };
    }

    void UpdateCursor()
    {
        const NSPoint mouse = [m_view convertPoint:[m_view.window mouseLocationOutsideOfEventStream] fromView:nil];
        const bool inside = NSPointInRect(mouse, m_view.bounds);
        if (!inside)
        {
            m_cursorSet = false;
            return;
        }
        ImGuiIO& io = ImGui::GetIO();
        if (io.ConfigFlags & ImGuiConfigFlags_NoMouseCursorChange) return;
        NSCursor* desired = CursorFor(ImGui::GetMouseCursor());
        if (!m_cursorSet || desired != [NSCursor currentCursor]) [desired set];
        m_cursorSet = true;
    }

    /// Development aid: SCC_EDITOR_SCREENSHOT=file.bmp saves a frame (the 90th, or
    /// SCC_EDITOR_SCREENSHOT_FRAME), the same as on Windows.
    id<MTLBuffer> MaybeCaptureScreenshot(id<MTLCommandBuffer> commands, id<MTLTexture> texture)
    {
        const char* at = std::getenv("SCC_EDITOR_SCREENSHOT_FRAME");
        if (++m_frames != (at && *at ? std::atoi(at) : 90)) return nil;
        const char* path = std::getenv("SCC_EDITOR_SCREENSHOT");
        if (!path || !*path || texture.framebufferOnly) return nil;
        const NSUInteger w = texture.width, h = texture.height;
        id<MTLBuffer> buffer = [m_device newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:texture
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(w, h, 1)
                            toBuffer:buffer
                   destinationOffset:0
              destinationBytesPerRow:w * 4
            destinationBytesPerImage:w * h * 4];
        [blit endEncoding];
        return buffer;
    }

    static void SaveScreenshot(id<MTLBuffer> buffer, int w, int h)
    {
        const char* path = std::getenv("SCC_EDITOR_SCREENSHOT");
        const int stride = (w * 3 + 3) & ~3;
        std::vector<char> pixels(size_t(stride) * size_t(h));
        const auto* src = static_cast<const unsigned char*>(buffer.contents);
        for (int y = 0; y < h; ++y) // BGRA top-down -> BGR bottom-up
        {
            const unsigned char* row = src + size_t(y) * size_t(w) * 4;
            char* dst = pixels.data() + size_t(h - 1 - y) * size_t(stride);
            for (int x = 0; x < w; ++x)
            {
                dst[x * 3 + 0] = char(row[x * 4 + 0]);
                dst[x * 3 + 1] = char(row[x * 4 + 1]);
                dst[x * 3 + 2] = char(row[x * 4 + 2]);
            }
        }
        auto put16 = [](std::ofstream& f, uint16_t v) { f.put(char(v & 0xFF)).put(char(v >> 8)); };
        auto put32 = [](std::ofstream& f, uint32_t v) { for (int i = 0; i < 4; ++i) f.put(char((v >> (8 * i)) & 0xFF)); };
        std::ofstream f(path, std::ios::binary);
        const uint32_t offBits = 14 + 40;
        put16(f, 0x4D42); // BITMAPFILEHEADER
        put32(f, uint32_t(offBits + pixels.size()));
        put32(f, 0);
        put32(f, offBits);
        put32(f, 40); // BITMAPINFOHEADER
        put32(f, uint32_t(w));
        put32(f, uint32_t(h));
        put16(f, 1);
        put16(f, 24);
        put32(f, 0);
        put32(f, uint32_t(pixels.size()));
        put32(f, 2835);
        put32(f, 2835);
        put32(f, 0);
        put32(f, 0);
        f.write(pixels.data(), std::streamsize(pixels.size()));
    }

    void Destroy()
    {
        [m_timer invalidate];
        m_timer = nil;
        if (m_view) m_view->owner = nullptr;
        if (m_ctx)
        {
            ContextScope scope(m_ctx);
            m_ui.reset();
            ImGui_ImplMetal_Shutdown();
            ImGui::GetIO().BackendPlatformUserData = nullptr;
            ImGui::DestroyContext(m_ctx);
            scope.prev = (scope.prev == m_ctx) ? nullptr : scope.prev;
            m_ctx = nullptr;
        }
        [m_view removeFromSuperview];
        m_view = nil;
        [m_root removeFromSuperview]; // and the container
        m_container = nil;
        m_root = nil;
        m_queue = nil;
        m_device = nil;
    }

    ChameleonPlugin& m_plugin;
    uint32_t m_width, m_height;
    float m_scale;
    float m_density = 1.0f;
    bool m_fontsDirty = false;
    bool m_inFrame = false;
    bool m_overlay = false; ///< the view covers the synth's editor while a popup is open
    bool m_cursorSet = false;
    int m_frames = 0;
    double m_time = 0.0;
    ImVec2 m_imePos{0, 0};
    float m_imeLineHeight = 0;

    SCCBoxView* m_root = nil;      ///< subview of the host's view
    SCCBoxView* m_container = nil; ///< the hosted editor's parent
    SCCEditorView* m_view = nil;   ///< the ImGui surface
    id<MTLDevice> m_device = nil;
    id<MTLCommandQueue> m_queue = nil;
    NSTimer* m_timer = nil;
    ImGuiContext* m_ctx = nullptr;
    std::unique_ptr<EditorUi> m_ui;
};

} // namespace scc

using scc::ContextScope;

@implementation SCCBoxView

- (instancetype)initWithFrame:(NSRect)frame
{
    self = [super initWithFrame:frame];
    if (!self) return nil;
    self.wantsLayer = YES;
    CGColorRef background = CGColorCreateSRGB(13 / 255.0, 16 / 255.0, 21 / 255.0, 1.0);
    self.layer.backgroundColor = background;
    CGColorRelease(background);
    return self;
}

- (BOOL)isFlipped { return YES; }

@end

@implementation SCCEditorView
{
    NSTrackingArea* _tracking;
    NSEvent* _lastMouseEvent;         ///< the last left-button down or drag: a drag out starts from it
    std::function<void()> _dragEnded; ///< a drag out of the view, when it is over
}

- (instancetype)initWithFrame:(NSRect)frame device:(id<MTLDevice>)device framebufferOnly:(BOOL)framebufferOnly
{
    self = [super initWithFrame:frame];
    if (!self) return nil;
    owner = nullptr;
    self.wantsLayer = YES;
    self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    CAMetalLayer* layer = (CAMetalLayer*)self.layer;
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = framebufferOnly;
    layer.opaque = YES;
    layer.maximumDrawableCount = 3;
    layer.displaySyncEnabled = NO; // never block the host's main thread waiting for vsync
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    layer.colorspace = srgb; // the theme colors are sRGB, also on wide-gamut displays
    CGColorSpaceRelease(srgb);

    _tracking = [[NSTrackingArea alloc]
        initWithRect:NSZeroRect
             options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect
               owner:self
            userInfo:nil];
    [self addTrackingArea:_tracking];
    [self registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
    return self;
}

- (CALayer*)makeBackingLayer
{
    return [CAMetalLayer layer];
}

- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)isFlipped { return YES; } // top-left origin, as ImGui
- (BOOL)isOpaque { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; } // a click works without activating the window first

- (void)viewDidChangeBackingProperties
{
    [super viewDidChangeBackingProperties];
    if (owner) owner->BackingChanged();
}

- (void)viewDidMoveToWindow
{
    [super viewDidMoveToWindow];
    if (owner) owner->BackingChanged();
}

// --- mouse ---

- (void)mousePosition:(NSEvent*)event io:(ImGuiIO&)io
{
    const NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    io.AddMouseSourceEvent(scc::MouseSource(event));
    io.AddMousePosEvent(float(p.x), float(p.y));
}

- (void)mouseButton:(NSEvent*)event down:(bool)down
{
    if (!owner || !owner->Context()) return;
    if (down && self.window.firstResponder != self) [self.window makeFirstResponder:self]; // keyboard for text fields
    ContextScope scope(owner->Context());
    ImGuiIO& io = ImGui::GetIO();
    scc::AddModifiers(io, event.modifierFlags);
    [self mousePosition:event io:io];
    const int button = int(event.buttonNumber);
    if (button >= 0 && button < ImGuiMouseButton_COUNT) io.AddMouseButtonEvent(button, down);
}

- (void)mouseMovedOrDragged:(NSEvent*)event
{
    if (!owner || !owner->Context()) return;
    ContextScope scope(owner->Context());
    ImGuiIO& io = ImGui::GetIO();
    scc::AddModifiers(io, event.modifierFlags);
    [self mousePosition:event io:io];
}

- (void)mouseDown:(NSEvent*)event
{
    _lastMouseEvent = event;
    [self mouseButton:event down:true];
}
- (void)mouseUp:(NSEvent*)event { [self mouseButton:event down:false]; }
- (void)rightMouseDown:(NSEvent*)event { [self mouseButton:event down:true]; }
- (void)rightMouseUp:(NSEvent*)event { [self mouseButton:event down:false]; }
- (void)otherMouseDown:(NSEvent*)event { [self mouseButton:event down:true]; }
- (void)otherMouseUp:(NSEvent*)event { [self mouseButton:event down:false]; }
- (void)mouseMoved:(NSEvent*)event { [self mouseMovedOrDragged:event]; }
- (void)mouseDragged:(NSEvent*)event
{
    _lastMouseEvent = event;
    [self mouseMovedOrDragged:event];
}
- (void)rightMouseDragged:(NSEvent*)event { [self mouseMovedOrDragged:event]; }
- (void)otherMouseDragged:(NSEvent*)event { [self mouseMovedOrDragged:event]; }
- (void)mouseEntered:(NSEvent*)event { [self mouseMovedOrDragged:event]; }

- (void)mouseExited:(NSEvent*)event
{
    if (!owner || !owner->Context() || [NSEvent pressedMouseButtons] != 0) return; // a drag keeps the position
    ContextScope scope(owner->Context());
    ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    [[NSCursor arrowCursor] set];
}

- (void)scrollWheel:(NSEvent*)event
{
    if (!owner || !owner->Context()) return;
    // A cancelled momentum scroll carries bogus deltas (macOS 12.1+).
    if (event.phase == NSEventPhaseCancelled) return;
    ContextScope scope(owner->Context());
    ImGuiIO& io = ImGui::GetIO();
    scc::AddModifiers(io, event.modifierFlags);
    double dx = event.scrollingDeltaX, dy = event.scrollingDeltaY;
    if (event.hasPreciseScrollingDeltas)
    {
        dx *= 0.01;
        dy *= 0.01;
    }
    if (dx != 0.0 || dy != 0.0) io.AddMouseWheelEvent(float(dx), float(dy));
}

// --- keyboard ---

/// True if the editor keeps keys to itself: a text field is active, keyboard navigation is in use or a
/// popup is open. Otherwise keys also go up the responder chain to the host (space: transport, ...).
- (bool)keepsKeyboard
{
    ImGuiIO& io = ImGui::GetIO();
    return io.WantTextInput || io.NavVisible || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}

- (void)keyDown:(NSEvent*)event
{
    if (!owner || !owner->Context())
    {
        [super keyDown:event];
        return;
    }
    bool keep = false, text = false;
    {
        ContextScope scope(owner->Context());
        ImGuiIO& io = ImGui::GetIO();
        scc::AddModifiers(io, event.modifierFlags);
        if (!event.isARepeat) // ImGui repeats held keys itself
        {
            const ImGuiKey key = scc::KeyCodeToImGuiKey(event.keyCode);
            io.AddKeyEvent(key, true);
            io.SetKeyEventNativeData(key, event.keyCode, -1);
        }
        keep = [self keepsKeyboard];
        text = io.WantTextInput;
    }
    if (text) [self interpretKeyEvents:@[ event ]]; // characters arrive in insertText:
    if (!keep) [super keyDown:event];
}

- (void)keyUp:(NSEvent*)event
{
    if (!owner || !owner->Context())
    {
        [super keyUp:event];
        return;
    }
    bool keep = false;
    {
        ContextScope scope(owner->Context());
        ImGuiIO& io = ImGui::GetIO();
        const ImGuiKey key = scc::KeyCodeToImGuiKey(event.keyCode);
        io.AddKeyEvent(key, false);
        io.SetKeyEventNativeData(key, event.keyCode, -1);
        keep = [self keepsKeyboard];
    }
    if (!keep) [super keyUp:event];
}

- (BOOL)performKeyEquivalent:(NSEvent*)event
{
    // Cmd+C/V/X/A/Z while typing belong to the text field, not to the host's menu. macOS sends no
    // keyUp for a key pressed with Cmd, so the release is queued right away.
    if (!owner || !owner->Context() || self.window.firstResponder != self) return [super performKeyEquivalent:event];
    ContextScope scope(owner->Context());
    ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput || !(event.modifierFlags & NSEventModifierFlagCommand)) return [super performKeyEquivalent:event];
    const ImGuiKey key = scc::KeyCodeToImGuiKey(event.keyCode);
    if (key == ImGuiKey_None) return [super performKeyEquivalent:event];
    scc::AddModifiers(io, event.modifierFlags);
    io.AddKeyEvent(key, true);
    io.AddKeyEvent(key, false);
    return YES;
}

- (void)flagsChanged:(NSEvent*)event
{
    if (!owner || !owner->Context())
    {
        [super flagsChanged:event];
        return;
    }
    {
        ContextScope scope(owner->Context());
        ImGuiIO& io = ImGui::GetIO();
        const NSEventModifierFlags flags = event.modifierFlags;
        scc::AddModifiers(io, flags);
        // Left and right modifier keys: device-dependent bits of the flags.
        const ImGuiKey key = scc::KeyCodeToImGuiKey(event.keyCode);
        NSEventModifierFlags mask = 0;
        switch (key)
        {
        case ImGuiKey_LeftCtrl: mask = 0x0001; break;
        case ImGuiKey_RightCtrl: mask = 0x2000; break;
        case ImGuiKey_LeftShift: mask = 0x0002; break;
        case ImGuiKey_RightShift: mask = 0x0004; break;
        case ImGuiKey_LeftSuper: mask = 0x0008; break;
        case ImGuiKey_RightSuper: mask = 0x0010; break;
        case ImGuiKey_LeftAlt: mask = 0x0020; break;
        case ImGuiKey_RightAlt: mask = 0x0040; break;
        default: break;
        }
        if (mask)
        {
            io.AddKeyEvent(key, (flags & mask) != 0);
            io.SetKeyEventNativeData(key, event.keyCode, -1);
        }
    }
    [super flagsChanged:event];
}

- (BOOL)becomeFirstResponder
{
    if (owner && owner->Context())
    {
        ContextScope scope(owner->Context());
        ImGui::GetIO().AddFocusEvent(true);
    }
    return YES;
}

- (BOOL)resignFirstResponder
{
    if (owner && owner->Context())
    {
        ContextScope scope(owner->Context());
        ImGui::GetIO().AddFocusEvent(false); // releases held keys
    }
    return YES;
}

// --- NSTextInputClient (text fields; no marked-text composition) ---

- (void)insertText:(id)string replacementRange:(NSRange)replacementRange
{
    if (!owner || !owner->Context()) return;
    NSString* chars = [string isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString*)string string] : (NSString*)string;
    const char* utf8 = chars.UTF8String;
    if (!utf8) return;
    ContextScope scope(owner->Context());
    ImGui::GetIO().AddInputCharactersUTF8(utf8);
}

- (void)doCommandBySelector:(SEL)selector
{
    // Editing keys (arrows, return, backspace) already went to ImGui as key events.
}

- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange
{
}
- (void)unmarkText
{
}
- (BOOL)hasMarkedText { return NO; }
- (NSRange)markedRange { return NSMakeRange(NSNotFound, 0); }
- (NSRange)selectedRange { return NSMakeRange(NSNotFound, 0); }
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return @[]; }
- (NSUInteger)characterIndexForPoint:(NSPoint)point { return NSNotFound; }

- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actualRange
{
    return nil;
}

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange
{
    if (!owner || !self.window) return NSZeroRect;
    const NSRect inWindow = [self convertRect:owner->ImeRect() toView:nil];
    return [self.window convertRectToScreen:inWindow];
}

// --- a file dragged out ---

- (BOOL)dragFileOut:(NSString*)path ended:(std::function<void()>)ended
{
    NSEvent* event = _lastMouseEvent;
    if (!event || ([NSEvent pressedMouseButtons] & 1) == 0) return NO;
    NSURL* url = [NSURL fileURLWithPath:path];
    NSDraggingItem* item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];
    const NSPoint p = [self convertPoint:[self.window mouseLocationOutsideOfEventStream] fromView:nil];
    [item setDraggingFrame:NSMakeRect(p.x - 16, p.y - 16, 32, 32) contents:[[NSWorkspace sharedWorkspace] iconForFile:path]];
    _dragEnded = std::move(ended);
    NSDraggingSession* session = [self beginDraggingSessionWithItems:@[ item ] event:event source:self];
    if (!session)
    {
        _dragEnded = nullptr;
        return NO;
    }
    session.animatesToStartingPositionsOnCancelOrFail = YES;
    return YES;
}

- (NSDragOperation)draggingSession:(NSDraggingSession*)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context
{
    return NSDragOperationCopy | NSDragOperationGeneric | NSDragOperationLink;
}

- (void)draggingSession:(NSDraggingSession*)session endedAtPoint:(NSPoint)screenPoint operation:(NSDragOperation)operation
{
    // the button came up in another program: ImGui lets go of it too
    auto ended = std::move(_dragEnded);
    _dragEnded = nullptr;
    if (owner && owner->Context())
    {
        ContextScope scope(owner->Context());
        ImGui::GetIO().AddMouseButtonEvent(0, false);
        if (ended) ended();
    }
}

// --- file drop ---

- (NSString*)droppedPath:(id<NSDraggingInfo>)info
{
    NSArray<NSURL*>* urls = [info.draggingPasteboard readObjectsForClasses:@[ [NSURL class] ]
                                                                    options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    return urls.count > 0 ? urls.firstObject.path : nil;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)info
{
    return [self droppedPath:info] ? NSDragOperationCopy : NSDragOperationNone;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)info
{
    NSString* path = [self droppedPath:info];
    if (!path || !owner) return NO;
    owner->FileDropped(path.fileSystemRepresentation); // one preset at a time
    return YES;
}

@end

namespace scc
{

const char* EditorWindow::PlatformApi() { return CLAP_WINDOW_API_COCOA; }
bool EditorWindow::UsesPhysicalPixels() { return false; }

std::unique_ptr<EditorWindow> EditorWindow::Create(ChameleonPlugin& plugin, uint32_t width, uint32_t height, double scale)
{
    return std::make_unique<EditorWindowMac>(plugin, width, height, scale);
}

namespace platform
{
bool DragFileOut(void* nativeView, const std::string& utf8Path, std::function<void()> ended)
{
    SCCEditorView* view = (__bridge SCCEditorView*)nativeView;
    NSString* path = [NSString stringWithUTF8String:utf8Path.c_str()];
    if (!view || !path) return false;
    return [view dragFileOut:path ended:std::move(ended)];
}
} // namespace platform

} // namespace scc
