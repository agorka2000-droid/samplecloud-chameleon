#include "scan_process.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace scc
{

namespace
{
nlohmann::json DescJson(const host::PluginDesc& p)
{
    return {{"format", host::FormatName(p.format)}, {"path", p.path},       {"id", p.id},
            {"name", p.name},                       {"vendor", p.vendor},   {"version", p.version},
            {"url", p.url},                         {"instrument", p.instrument}, {"features", p.features}};
}

std::string Str(const nlohmann::json& j, const char* k)
{
    const auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}
} // namespace

std::string ScanResultJson(const std::vector<host::PluginDesc>& plugins, const std::string& error)
{
    nlohmann::json out;
    out["ok"] = !plugins.empty();
    if (plugins.empty())
        out["error"] = error.empty() ? "no plugins in the module" : error;
    else
    {
        out["plugins"] = nlohmann::json::array();
        for (const auto& p : plugins) out["plugins"].push_back(DescJson(p));
    }
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool ParseScanResultJson(const std::string& text, ScanResult& out)
{
    const auto j = nlohmann::json::parse(text, nullptr, false);
    if (!j.is_object()) return false;
    out = {};
    out.ok = j.value("ok", false);
    out.error = Str(j, "error");
    if (const auto it = j.find("plugins"); it != j.end() && it->is_array())
        for (const auto& x : *it)
        {
            host::PluginDesc d;
            if (!host::ParseFormat(Str(x, "format"), d.format)) continue;
            d.path = Str(x, "path");
            d.id = Str(x, "id");
            d.name = Str(x, "name");
            d.vendor = Str(x, "vendor");
            d.version = Str(x, "version");
            d.url = Str(x, "url");
            d.instrument = x.value("instrument", false);
            if (const auto f = x.find("features"); f != x.end() && f->is_array())
                for (const auto& s : *f)
                    if (s.is_string()) d.features.push_back(s.get<std::string>());
            out.plugins.push_back(std::move(d));
        }
    return true;
}

int RunScanChild(const std::string& format, const std::string& modulePath, const std::string& outPath)
{
    host::Format f;
    std::string error;
    std::vector<host::PluginDesc> plugins;
    if (!host::ParseFormat(format, f))
        error = "unknown format " + format;
    else
        plugins = host::DescribeModule(f, modulePath, error);
    const std::string text = ScanResultJson(plugins, error);
    std::ofstream out(fs::u8path(outPath), std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    return plugins.empty() ? 1 : 0;
}

#ifdef _WIN32

namespace
{
std::wstring Wide(const std::string& s) { return fs::u8path(s).wstring(); }

std::wstring ThisModulePath()
{
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ThisModulePath), &m);
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(m, path.data(), DWORD(path.size()));
    path.resize(n);
    return path;
}

std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }
} // namespace

ScanResult ScanInChildProcess(host::Format format, const std::string& utf8Path, int timeoutMs, const std::atomic<bool>* cancel,
                              const std::string& exePath)
{
    ScanResult r;
    std::mt19937_64 rng(uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path outFile = fs::temp_directory_path() / ("scc-scan-" + std::to_string(rng()) + ".json");

    wchar_t sysDir[MAX_PATH];
    GetSystemDirectoryW(sysDir, MAX_PATH);
    const std::wstring rundll = std::wstring(sysDir) + L"\\rundll32.exe";
    // rundll32 "<module>",SccScan <format> (rundll32 calls the export SccScanW, with a Unicode command line) "<plugin>" "<out>"
    std::wstring cmd = Quote(rundll) + L" " + Quote(ThisModulePath()) + L",SccScan " + Wide(host::FormatName(format)) + L" " +
                       Quote(Wide(utf8Path)) + L" " + Quote(outFile.wstring());
    // scc-scan <format> <plugin> --out <file>
    if (!exePath.empty())
        cmd = Quote(Wide(exePath)) + L" " + Wide(host::FormatName(format)) + L" " + Quote(Wide(utf8Path)) + L" --out " + Quote(outFile.wstring());

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_DEFAULT_ERROR_MODE, nullptr, nullptr, &si, &pi))
    {
        r.error = "cannot start the scanner (error " + std::to_string(GetLastError()) + ")";
        return r;
    }
    DWORD wait = WAIT_TIMEOUT;
    bool cancelled = false;
    for (int waited = 0; waited < timeoutMs; waited += 100)
    {
        wait = WaitForSingleObject(pi.hProcess, 100);
        if (wait != WAIT_TIMEOUT) break;
        if (cancel && cancel->load())
        {
            cancelled = true;
            break;
        }
    }
    DWORD code = 0;
    if (wait == WAIT_TIMEOUT)
    {
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
        r.error = cancelled ? "cancelled" : "timed out while loading";
    }
    else
        GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    std::ifstream in(outFile, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    in.close();
    std::error_code ec;
    fs::remove(outFile, ec);
    if (wait == WAIT_TIMEOUT) return r;
    if (!ParseScanResultJson(ss.str(), r))
    {
        char hex[16];
        std::snprintf(hex, sizeof(hex), "%08lX", static_cast<unsigned long>(code));
        r = {};
        r.error = std::string("crashed while loading (exit code 0x") + hex + ")";
    }
    return r;
}

#else

ScanResult ScanInChildProcess(host::Format, const std::string&, int, const std::atomic<bool>*, const std::string&)
{
    ScanResult r;
    r.error = "out-of-process scan is not implemented on this OS yet";
    return r;
}

#endif

} // namespace scc
