// scc-scan: lists the plugin classes of one module file as JSON on stdout. Chameleon runs it in its
// own process for every new or changed plugin file, so that a plugin that crashes while it loads
// takes only the scanner down (and lands on the block list).
//
//   scc-scan <clap|vst3> <path> [--out <file>]
//
// Output: {"ok":true,"plugins":[{"format","path","id","name","vendor","version","url","instrument","features"}]}
// or {"ok":false,"error":"..."}; exit code 0 / 1.

#include "host/hosted_plugin.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace
{
std::string Arg(int i, char** argv)
{
#ifdef _WIN32
    // UTF-8 arguments: take the wide command line.
    int n = 0;
    wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n);
    std::string s;
    if (w && i < n)
    {
        const int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
        s.resize(size_t(len > 0 ? len - 1 : 0));
        if (len > 1) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), len, nullptr, nullptr);
    }
    LocalFree(w);
    return s;
#else
    return argv[i];
#endif
}
} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    // No "the plugin crashed" dialog boxes: the parent sees the exit code.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#endif
    nlohmann::json out;
    scc::host::Format format = scc::host::Format::Clap;
    if (argc < 3 || !scc::host::ParseFormat(Arg(1, argv), format))
    {
        std::fprintf(stderr, "usage: scc-scan <clap|vst3> <path>\n");
        return 2;
    }
    const std::string path = Arg(2, argv);
    std::string error;
    const auto plugins = scc::host::DescribeModule(format, path, error);
    if (plugins.empty())
    {
        out["ok"] = false;
        out["error"] = error.empty() ? "no plugins in the module" : error;
    }
    else
    {
        out["ok"] = true;
        out["plugins"] = nlohmann::json::array();
        for (const auto& p : plugins)
            out["plugins"].push_back({{"format", scc::host::FormatName(p.format)},
                                      {"path", p.path},
                                      {"id", p.id},
                                      {"name", p.name},
                                      {"vendor", p.vendor},
                                      {"version", p.version},
                                      {"url", p.url},
                                      {"instrument", p.instrument},
                                      {"features", p.features}});
    }
    const std::string text = out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    if (argc >= 5 && Arg(3, argv) == "--out")
    {
        std::ofstream f(std::filesystem::u8path(Arg(4, argv)), std::ios::binary | std::ios::trunc);
        f << text;
    }
    else
    {
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
    // Leave without running the plugins' static destructors and module unloading: some crash there,
    // and the answer is already out.
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), plugins.empty() ? 1 : 0);
#else
    _exit(plugins.empty() ? 1 : 0);
#endif
    return plugins.empty() ? 1 : 0;
}
