// The exported entry points. make_clapfirst_plugins compiles this file once per plugin format.
//
// Besides clap_entry, Windows builds export SccScanW for rundll32: Chameleon scans each plugin
// module in a child process ("rundll32 <this module>,SccScan <format> <plugin> <out file>"), so a
// plugin that crashes while it loads does not take the host down, and no extra executable ships.

#include "plugin_entry.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <string>
#endif

extern "C"
{
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#endif

    CLAP_EXPORT const clap_plugin_entry clap_entry = {CLAP_VERSION_INIT, scc_entry_init, scc_entry_deinit, scc_entry_get_factory};

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#ifdef _WIN32
    __declspec(dllexport) void CALLBACK SccScanW(HWND, HINSTANCE, LPWSTR cmdLine, int)
    {
        // No "the plugin crashed" dialogs: the parent reads the exit code.
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        int argc = 0;
        wchar_t** argv = CommandLineToArgvW(cmdLine, &argc);
        auto utf8 = [](const wchar_t* w) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            std::string s(size_t(n > 1 ? n - 1 : 0), '\0');
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
            return s;
        };
        int code = 2;
        if (argv && argc >= 3) code = scc_run_scan_child(utf8(argv[0]).c_str(), utf8(argv[1]).c_str(), utf8(argv[2]).c_str());
        LocalFree(argv);
        // Leave at once: plugins' static destructors and unloading are where some crash.
        TerminateProcess(GetCurrentProcess(), UINT(code));
    }
#endif
}
