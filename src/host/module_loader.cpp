#include "module_loader.h"

#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <cstdio>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace scc::host
{

std::string ClapBinaryPath(const std::string& utf8Path)
{
    namespace fs = std::filesystem;
    const fs::path p = fs::u8path(utf8Path);
    std::error_code ec;
    if (!fs::is_directory(p, ec)) return utf8Path;
#if defined(__APPLE__)
    return utf8Path; // a macOS bundle is opened as a bundle (LoadModule)
#else
#ifdef _WIN32
    const fs::path bin = p / "Contents" / "x86_64-win" / p.filename();
#else
    const fs::path bin = p / "Contents" / "x86_64-linux" / p.filename();
#endif
    return fs::exists(bin, ec) ? bin.u8string() : utf8Path;
#endif
}

void* LoadModule(const std::string& utf8Path, std::string& error)
{
#ifdef _WIN32
    const std::wstring w = std::filesystem::u8path(utf8Path).wstring();
    // Look for the plugin's own DLLs next to it first.
    HMODULE m = LoadLibraryExW(w.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) m = LoadLibraryW(w.c_str());
    if (!m)
    {
        error = "cannot load the module (error " + std::to_string(GetLastError()) + ")";
        return nullptr;
    }
    return m;
#else
    std::string file = utf8Path;
#ifdef __APPLE__
    // A bundle (.clap): open the executable its Info.plist names, Contents/MacOS/<name>.
    std::error_code ec;
    if (std::filesystem::is_directory(std::filesystem::u8path(utf8Path), ec))
    {
        file.clear();
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(utf8Path.c_str()),
                                                               CFIndex(utf8Path.size()), true);
        CFBundleRef bundle = url ? CFBundleCreate(kCFAllocatorDefault, url) : nullptr;
        CFURLRef exe = bundle ? CFBundleCopyExecutableURL(bundle) : nullptr;
        char buf[4096];
        if (exe && CFURLGetFileSystemRepresentation(exe, true, reinterpret_cast<UInt8*>(buf), sizeof(buf))) file = buf;
        if (exe) CFRelease(exe);
        if (bundle) CFRelease(bundle);
        if (url) CFRelease(url);
        if (file.empty())
        {
            error = "not a loadable bundle (no executable in Contents/MacOS)";
            return nullptr;
        }
    }
#endif
    void* m = dlopen(file.c_str(), RTLD_LOCAL | RTLD_NOW);
    if (!m) error = dlerror() ? dlerror() : "cannot load the module";
    return m;
#endif
}

void* ModuleSymbol(void* module, const char* name)
{
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(module), name));
#else
    return dlsym(module, name);
#endif
}

void DebugLog(const char* msg)
{
    if (!msg) return;
#ifdef _WIN32
    OutputDebugStringA("[Chameleon] ");
    OutputDebugStringA(msg);
    OutputDebugStringA("\n");
#else
    std::fprintf(stderr, "[Chameleon] %s\n", msg);
#endif
}

} // namespace scc::host
