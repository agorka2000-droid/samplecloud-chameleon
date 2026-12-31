#include "../editor_platform.h"

#include <functional>
#include <map>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <ole2.h>
#include <wincodec.h>

namespace fs = std::filesystem;

namespace scc::platform
{

namespace
{
std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string WideToUtf8(const wchar_t* w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

fs::path KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR p = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}
} // namespace

std::optional<std::string> PickPresetFile(void* nativeParent, const std::string& initialUtf8Path)
{
    // The host's UI thread is normally STA already; initialize COM only if it is not.
    const HRESULT coInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    std::optional<std::string> result;

    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
    {
        const COMDLG_FILTERSPEC filters[] = {{L"Presets (*.fxp, *.fxb, *.vstpreset, *.odin, *.mlprog, *.sxsnp, *.ff2preset, *.xml, *.json)",
             L"*.fxp;*.fxb;*.vstpreset;*.odin;*.mlprog;*.sxsnp;*.ff2preset;*.xml;*.json"}, {L"All files (*.*)", L"*.*"}};
        dlg->SetFileTypes(UINT(std::size(filters)), filters);
        dlg->SetTitle(L"Open a preset file");
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);

        if (!initialUtf8Path.empty())
        {
            const fs::path folder = fs::path(Utf8ToWide(initialUtf8Path)).parent_path();
            IShellItem* item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&item))))
            {
                dlg->SetFolder(item);
                item->Release();
            }
        }

        if (SUCCEEDED(dlg->Show(static_cast<HWND>(nativeParent))))
        {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)))
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
                {
                    result = WideToUtf8(path);
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dlg->Release();
    }

    if (SUCCEEDED(coInit)) CoUninitialize();
    return result;
}

std::optional<std::string> PickFolder(void* nativeParent, const std::string& title, const std::string& initialUtf8Path)
{
    const HRESULT coInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    std::optional<std::string> result;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
    {
        dlg->SetTitle(Utf8ToWide(title).c_str());
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        if (!initialUtf8Path.empty())
        {
            IShellItem* item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(Utf8ToWide(initialUtf8Path).c_str(), nullptr, IID_PPV_ARGS(&item))))
            {
                dlg->SetFolder(item);
                item->Release();
            }
        }
        if (SUCCEEDED(dlg->Show(static_cast<HWND>(nativeParent))))
        {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)))
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
                {
                    result = WideToUtf8(path);
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    if (SUCCEEDED(coInit)) CoUninitialize();
    return result;
}

bool OpenFolder(const std::string& utf8Path)
{
    const std::wstring path = Utf8ToWide(utf8Path);
    std::error_code ec;
    if (path.empty() || !fs::is_directory(fs::path(path), ec)) return false;
    // ShellExecute needs COM on the calling thread, which a host may not have set up
    const HRESULT coInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    AllowSetForegroundWindow(ASFW_ANY); // let the Explorer window come to the front
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"explore";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOWNORMAL;
    bool ok = ShellExecuteExW(&sei) != FALSE;
    if (!ok)
    {
        // no "explore" verb registered: start Explorer on the folder
        const std::wstring args = L"\"" + path + L"\"";
        sei.lpVerb = nullptr;
        sei.lpFile = L"explorer.exe";
        sei.lpParameters = args.c_str();
        ok = ShellExecuteExW(&sei) != FALSE;
    }
    if (SUCCEEDED(coInit)) CoUninitialize();
    return ok;
}

std::vector<fs::path> UIFontFiles()
{
    const fs::path fonts = KnownFolder(FOLDERID_Fonts);
    return {fonts / L"segoeui.ttf", fonts / L"seguisb.ttf"};
}

void OpenUrl(const char* url) { ShellExecuteW(nullptr, L"open", Utf8ToWide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

bool DecodeImage(const std::string& utf8Path, int& width, int& height, std::vector<unsigned char>& rgba)
{
    // Windows Imaging Component; COM may already be set up on this thread by the host
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    {
        IWICImagingFactory* factory = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICBitmapSource* converted = nullptr;
        UINT w = 0, h = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateDecoderFromFilename(Utf8ToWide(utf8Path).c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(WICConvertBitmapSource(GUID_WICPixelFormat32bppRGBA, frame, &converted)) &&
            SUCCEEDED(converted->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 8192 && h <= 8192)
        {
            rgba.assign(size_t(w) * size_t(h) * 4, 0);
            if (SUCCEEDED(converted->CopyPixels(nullptr, w * 4, UINT(rgba.size()), rgba.data())))
            {
                width = int(w);
                height = int(h);
                ok = true;
            }
        }
        if (converted) converted->Release();
        if (frame) frame->Release();
        if (decoder) decoder->Release();
        if (factory) factory->Release();
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return ok;
}

namespace
{
std::map<UINT_PTR, std::function<void()>>& Timers()
{
    static std::map<UINT_PTR, std::function<void()>> timers; // main thread only
    return timers;
}

void CALLBACK TimerProc(HWND, UINT, UINT_PTR id, DWORD)
{
    auto& timers = Timers();
    const auto it = timers.find(id);
    if (it == timers.end()) return;
    auto fn = it->second; // the callback may stop its own timer
    fn();
}
} // namespace

int StartTimer(unsigned intervalMs, std::function<void()> fn)
{
    const UINT_PTR id = SetTimer(nullptr, 0, intervalMs, &TimerProc);
    if (!id) return 0;
    Timers()[id] = std::move(fn);
    return int(id);
}

void StopTimer(int id)
{
    if (!id) return;
    KillTimer(nullptr, UINT_PTR(id));
    Timers().erase(UINT_PTR(id));
}

namespace
{
/// The source side of an OLE drag: drop when the left button comes up, cancel on Escape.
class DropSource final : public IDropSource
{
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource)
        {
            *out = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = --m_refs;
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override
    {
        if (escape) return DRAGDROP_S_CANCEL;
        if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

private:
    ULONG m_refs = 1;
};
} // namespace

bool DragFileOut(void* nativeView, const std::string& utf8Path, std::function<void()> ended)
{
    HWND hwnd = static_cast<HWND>(nativeView);
    // let go already: OLE would drop the file at once, on whatever is under the pointer
    if (!(GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000))
    {
        if (ended) ended();
        return true;
    }
    const HRESULT ole = OleInitialize(nullptr); // the host's UI thread has it mostly; S_FALSE then
    const bool undoOle = SUCCEEDED(ole);
    bool started = false;
    IShellItem* item = nullptr;
    IDataObject* data = nullptr;
    // the shell's own data object for the file: what Explorer gives (CF_HDROP and the rest), so
    // every program that takes files from Explorer takes this one
    std::wstring wpath = Utf8ToWide(utf8Path);
    for (auto& c : wpath)
        if (c == L'/') c = L'\\';
    if (SUCCEEDED(SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
        SUCCEEDED(item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data))))
    {
        // a picture under the pointer, as from Explorer
        IDragSourceHelper* helper = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&helper))))
        {
            POINT pt{};
            GetCursorPos(&pt);
            SHDRAGIMAGE img{};
            img.sizeDragImage = {48, 48};
            img.ptOffset = {24, 24};
            SHFILEINFOW fi{};
            if (SHGetFileInfoW(wpath.c_str(), 0, &fi, sizeof fi, SHGFI_ICON | SHGFI_LARGEICON) && fi.hIcon)
            {
                HDC screen = GetDC(nullptr);
                HDC dc = CreateCompatibleDC(screen);
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = 48;
                bi.bmiHeader.biHeight = -48;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                if (bmp)
                {
                    HGDIOBJ old = SelectObject(dc, bmp);
                    DrawIconEx(dc, 8, 8, fi.hIcon, 32, 32, 0, nullptr, DI_NORMAL);
                    SelectObject(dc, old);
                    img.hbmpDragImage = bmp;
                    img.crColorKey = CLR_NONE;
                    if (FAILED(helper->InitializeFromBitmap(&img, data))) DeleteObject(bmp); // the helper owns it otherwise
                }
                DeleteDC(dc);
                ReleaseDC(nullptr, screen);
                DestroyIcon(fi.hIcon);
            }
            helper->Release();
        }
        auto* source = new DropSource();
        DWORD effect = 0;
        const HRESULT hr = DoDragDrop(data, source, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
        source->Release();
        started = SUCCEEDED(hr);
    }
    if (data) data->Release();
    if (item) item->Release();
    if (undoOle) OleUninitialize();
    if (started)
    {
        // the button came up in another window: the editor's mouse handling lets go of it too
        POINT pt{};
        GetCursorPos(&pt);
        if (hwnd) ScreenToClient(hwnd, &pt), PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(short(pt.x), short(pt.y)));
        if (ended) ended();
    }
    return started;
}

} // namespace scc::platform
