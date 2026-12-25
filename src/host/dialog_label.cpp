#include "dialog_label.h"

#include <algorithm>
#include <cwchar>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace scc::host
{
#ifdef _WIN32
namespace
{
thread_local DialogLabel* t_current = nullptr;
const wchar_t* const kSeen = L"SampleCloudChameleonLabeled";

std::string Narrow(const std::wstring& w)
{
    std::string out(size_t(WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr)), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), out.data(), int(out.size()), nullptr, nullptr);
    return out;
}

std::wstring Widen(const std::string& s)
{
    std::wstring out(size_t(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0)), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), int(out.size()));
    return out;
}

std::wstring TextOf(HWND w)
{
    wchar_t buf[1024] = {};
    return std::wstring(buf, size_t(std::max(0, GetWindowTextW(w, buf, 1024))));
}

BOOL CALLBACK FirstText(HWND child, LPARAM out)
{
    wchar_t cls[16] = {};
    GetClassNameW(child, cls, 16);
    if (_wcsicmp(cls, L"Static") != 0) return TRUE;
    auto& text = *reinterpret_cast<std::wstring*>(out);
    text = TextOf(child); // the icon is a static without text
    return text.empty();
}

/// Makes the box wide enough for its new title, on the monitor it is on.
void FitTitle(HWND box, const std::wstring& title)
{
    NONCLIENTMETRICSW m{};
    m.cbSize = sizeof m;
    RECT r{};
    if (!SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0) || !GetWindowRect(box, &r)) return;
    const HDC dc = GetDC(box);
    const HFONT font = CreateFontIndirectW(&m.lfCaptionFont);
    const HGDIOBJ old = SelectObject(dc, font);
    SIZE size{};
    GetTextExtentPoint32W(dc, title.c_str(), int(title.size()), &size);
    SelectObject(dc, old);
    DeleteObject(font);
    ReleaseDC(box, dc);
    MONITORINFO mon{};
    mon.cbSize = sizeof mon;
    if (!GetMonitorInfoW(MonitorFromWindow(box, MONITOR_DEFAULTTONEAREST), &mon)) return;
    const int screen = int(mon.rcWork.right - mon.rcWork.left);
    const int have = int(r.right - r.left);
    const int want = std::min(int(size.cx) + GetSystemMetrics(SM_CXSIZE) * 2 + 24, screen * 9 / 10);
    if (want <= have) return;
    const int x = std::clamp(int(r.left) - (want - have) / 2, int(mon.rcWork.left), int(mon.rcWork.right) - want);
    SetWindowPos(box, nullptr, x, r.top, want, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
}
} // namespace

struct DialogLabelHook
{
    static LRESULT CALLBACK Proc(int code, WPARAM wp, LPARAM lp)
    {
        // activation: the box has its title and text, and is about to show
        if (code == HCBT_ACTIVATE && t_current) Label(*t_current, reinterpret_cast<HWND>(wp));
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static void Label(DialogLabel& d, HWND box)
    {
        wchar_t cls[16] = {};
        GetClassNameW(box, cls, 16);
        if (std::wcscmp(cls, L"#32770") != 0 || GetPropW(box, kSeen)) return;
        SetPropW(box, kSeen, reinterpret_cast<HANDLE>(1));
        const std::wstring title = TextOf(box);
        std::wstring text;
        EnumChildWindows(box, FirstText, reinterpret_cast<LPARAM>(&text));
        if (d.m_message.empty()) d.m_message = Narrow(text.empty() ? title : text);
        const std::wstring full = Widen(d.m_label) + (title.empty() ? L"" : L" - " + title);
        SetWindowTextW(box, full.c_str());
        FitTitle(box, full);
    }

    static void Start(DialogLabel& d)
    {
        d.m_outer = std::exchange(t_current, &d);
        d.m_hook = SetWindowsHookExW(WH_CBT, Proc, nullptr, GetCurrentThreadId());
    }
    static void Stop(DialogLabel& d)
    {
        if (d.m_hook) UnhookWindowsHookEx(static_cast<HHOOK>(d.m_hook));
        t_current = d.m_outer;
    }
};

DialogLabel::DialogLabel(std::string label) : m_label(std::move(label)) { DialogLabelHook::Start(*this); }
DialogLabel::~DialogLabel() { DialogLabelHook::Stop(*this); }
#else
DialogLabel::DialogLabel(std::string label) : m_label(std::move(label)) {}
DialogLabel::~DialogLabel() = default;
#endif
} // namespace scc::host
