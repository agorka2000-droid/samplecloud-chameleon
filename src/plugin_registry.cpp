#include "plugin_registry.h"

#include "cloud_session.h"
#include "host/module_loader.h"
#include "plugin_info.h"
#include "scan_process.h"
#include "settings.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <cstring>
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
constexpr int kScanTimeoutMs = 30000;
constexpr int kCacheVersion = 1;

std::string Lower(std::string s)
{
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string EnvPath(const char* name)
{
#ifdef _WIN32
    wchar_t buf[32768];
    std::wstring wname(name, name + std::strlen(name));
    const DWORD n = GetEnvironmentVariableW(wname.c_str(), buf, 32768);
    return n > 0 && n < 32768 ? fs::path(std::wstring(buf, n)).u8string() : std::string();
#else
    const char* v = std::getenv(name);
    return v ? v : "";
#endif
}

std::vector<std::string> SplitPathList(const std::string& s)
{
    std::vector<std::string> out;
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    std::string cur;
    for (char c : s)
    {
        if (c == sep)
        {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        }
        else
            cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

/// The file whose size and time say whether a module changed: the binary inside a bundle.
fs::path StampFile(const fs::path& module, host::Format format)
{
    if (format == host::Format::Clap) return fs::u8path(host::ClapBinaryPath(module.u8string()));
    if (format == host::Format::Vst3 && fs::is_directory(module))
    {
#ifdef _WIN32
        const fs::path bin = module / "Contents" / "x86_64-win" / module.filename();
#elif defined(__APPLE__)
        const fs::path bin = module / "Contents" / "MacOS" / module.stem();
#else
        const fs::path bin = module / "Contents" / "x86_64-linux" / (module.stem().u8string() + ".so");
#endif
        std::error_code ec;
        if (fs::exists(bin, ec)) return bin;
    }
    return module;
}

void Stamp(const fs::path& module, host::Format format, int64_t& size, int64_t& mtime)
{
    std::error_code ec;
    const fs::path f = StampFile(module, format);
    size = fs::is_regular_file(f, ec) ? int64_t(fs::file_size(f, ec)) : 0;
    mtime = int64_t(fs::last_write_time(f, ec).time_since_epoch().count());
}

/// Every module of the format under a folder; a .vst3 bundle is not entered.
void Collect(const fs::path& root, host::Format format, std::vector<fs::path>& out, std::set<std::string>& seen)
{
    const std::string ext = format == host::Format::Clap ? ".clap" : ".vst3";
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec))
    {
        const fs::path& p = it->path();
        if (Lower(p.extension().u8string()) != ext) continue;
#ifndef __APPLE__
        // Outside macOS a CLAP is one file. Some installers put it in a folder
        // with the same name (TAL: CLAP\TAL-NoiseMaker.clap\TAL-NoiseMaker.clap),
        // so such a folder is walked into, not loaded.
        if (format == host::Format::Clap && it->is_directory(ec)) continue;
#endif
        if (it->is_directory(ec)) it.disable_recursion_pending(); // a bundle
        const std::string key = Lower(fs::weakly_canonical(p, ec).u8string());
        if (seen.insert(key).second) out.push_back(p);
    }
}

/// Chameleon itself is not offered as a plugin to load.
bool IsSelf(const host::PluginDesc& d) { return d.id == SCC_ID || d.name == SCC_NAME; }
} // namespace

PluginRegistry& PluginRegistry::Instance()
{
    static PluginRegistry r;
    return r;
}

PluginRegistry::~PluginRegistry()
{
    // Normally Shutdown() ran already (the last instance, or clap_entry deinit).
    m_quit = true;
    if (m_thread.joinable()) m_thread.detach();
}

std::string PluginRegistry::CacheFilePath() { return (fs::u8path(CloudSession::DataFolder()) / "plugins.json").u8string(); }

std::vector<std::string> PluginRegistry::Folders(host::Format format)
{
    std::vector<std::string> out;
#ifdef _WIN32
    const std::string common = EnvPath("COMMONPROGRAMFILES");
    const std::string local = EnvPath("LOCALAPPDATA");
    const char* sub = format == host::Format::Clap ? "CLAP" : "VST3";
    if (!common.empty()) out.push_back((fs::u8path(common) / sub).u8string());
    if (!local.empty()) out.push_back((fs::u8path(local) / "Programs" / "Common" / sub).u8string());
#elif defined(__APPLE__)
    const std::string home = EnvPath("HOME");
    const char* sub = format == host::Format::Clap ? "CLAP" : "VST3";
    out.push_back(std::string("/Library/Audio/Plug-Ins/") + sub);
    if (!home.empty()) out.push_back(home + "/Library/Audio/Plug-Ins/" + sub);
#else
    const std::string home = EnvPath("HOME");
    if (format == host::Format::Clap)
    {
        out.push_back("/usr/lib/clap");
        if (!home.empty()) out.push_back(home + "/.clap");
    }
    else
    {
        out.push_back("/usr/lib/vst3");
        out.push_back("/usr/local/lib/vst3");
        if (!home.empty()) out.push_back(home + "/.vst3");
    }
#endif
    if (format == host::Format::Clap)
        for (const auto& p : SplitPathList(EnvPath("CLAP_PATH"))) out.push_back(p);
    for (const auto& p : GetSettings().pluginFolders) out.push_back(p);
    return out;
}

void PluginRegistry::LoadCacheLocked()
{
    if (m_cacheLoaded) return;
    m_cacheLoaded = true;
    std::ifstream in(fs::u8path(CacheFilePath()), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (!j.is_object() || j.value("version", 0) != kCacheVersion) return;
    const auto it = j.find("modules");
    if (it == j.end() || !it->is_array()) return;
    for (const auto& m : *it)
    {
        if (!m.is_object()) continue;
        ScanEntry e;
        e.path = m.value("path", std::string());
        if (!host::ParseFormat(m.value("format", std::string()), e.format) || e.path.empty()) continue;
        e.size = m.value("size", int64_t(0));
        e.mtime = m.value("mtime", int64_t(0));
        ScanResult r;
        if (const auto s = m.find("scan"); s != m.end()) ParseScanResultJson(s->dump(), r);
        e.ok = r.ok;
        e.error = r.error;
        e.plugins = std::move(r.plugins);
        m_snap.entries.push_back(std::move(e));
    }
    m_snap.generation++;
}

void PluginRegistry::SaveCacheLocked()
{
    nlohmann::json j;
    j["version"] = kCacheVersion;
    j["modules"] = nlohmann::json::array();
    for (const auto& e : m_snap.entries)
    {
        nlohmann::json scan = nlohmann::json::parse(ScanResultJson(e.plugins, e.error), nullptr, false);
        j["modules"].push_back({{"path", e.path}, {"format", host::FormatName(e.format)}, {"size", e.size}, {"mtime", e.mtime}, {"scan", scan}});
    }
    const fs::path file = fs::u8path(CacheFilePath());
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path tmp = fs::path(file).concat(".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << j.dump(1, ' ', false, nlohmann::json::error_handler_t::replace);
        if (!out) return;
    }
    fs::rename(tmp, file, ec);
}

void PluginRegistry::Scan(bool force, bool retryFailed)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    LoadCacheLocked();
    if (m_snap.scanning || (m_started && !force)) return;
    if (m_thread.joinable()) m_thread.join(); // the last scan, finished
    m_started = true;
    m_quit = false;
    m_snap.scanning = true;
    m_thread = std::thread([this, retryFailed] { Run(retryFailed); });
}

void PluginRegistry::Shutdown()
{
    m_quit = true;
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snap.scanning = false;
    m_started = m_snap.scannedOnce;
}

void PluginRegistry::Run(bool retryFailed)
{
    // the modules on disk now
    std::vector<std::pair<fs::path, host::Format>> modules;
    std::set<std::string> seen;
    for (host::Format f : {host::Format::Clap, host::Format::Vst3})
    {
        std::vector<fs::path> found;
        for (const auto& folder : Folders(f)) Collect(fs::u8path(folder), f, found, seen);
        for (auto& p : found) modules.emplace_back(std::move(p), f);
    }

    std::vector<ScanEntry> old;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old = m_snap.entries;
    }
    std::vector<ScanEntry> result;
    std::vector<std::pair<ScanEntry, bool>> todo; // entry, needs a scan
    for (const auto& [path, format] : modules)
    {
        ScanEntry e;
        e.path = path.u8string();
        e.format = format;
        Stamp(path, format, e.size, e.mtime);
        const auto it = std::find_if(old.begin(), old.end(), [&](const ScanEntry& o) {
            return o.format == format && Lower(o.path) == Lower(e.path) && o.size == e.size && o.mtime == e.mtime;
        });
        if (it != old.end() && (it->ok || !retryFailed || it->error == kSelfModuleError))
            result.push_back(*it);
        else
            todo.emplace_back(std::move(e), true);
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snap.entries = result; // modules that went away are dropped
        m_snap.total = int(todo.size());
        m_snap.done = 0;
        m_snap.generation++;
    }

    for (auto& [e, _] : todo)
    {
        if (m_quit) break;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_snap.current = e.path;
        }
        ScanResult r = ScanInChildProcess(e.format, e.path, kScanTimeoutMs, &m_quit);
        if (m_quit) break;
        e.ok = r.ok;
        e.error = r.ok ? std::string() : (r.error.empty() ? "not a plugin" : r.error);
        for (auto& d : r.plugins)
            if (!IsSelf(d)) e.plugins.push_back(std::move(d));
        if (r.ok && e.plugins.empty()) e.error = kSelfModuleError;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snap.entries.push_back(e);
        m_snap.done++;
        m_snap.generation++;
        SaveCacheLocked();
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    std::sort(m_snap.entries.begin(), m_snap.entries.end(), [](const ScanEntry& a, const ScanEntry& b) { return Lower(a.path) < Lower(b.path); });
    if (!m_quit) SaveCacheLocked();
    m_snap.current.clear();
    m_snap.scanning = false;
    m_snap.scannedOnce = m_snap.scannedOnce || !m_quit;
    m_snap.generation++;
}

PluginRegistry::Snapshot PluginRegistry::Read()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    LoadCacheLocked();
    return m_snap;
}

uint64_t PluginRegistry::Generation()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    LoadCacheLocked();
    return m_snap.generation;
}

std::vector<host::PluginDesc> PluginRegistry::Plugins(bool instrumentsOnly)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    LoadCacheLocked();
    std::vector<host::PluginDesc> out;
    for (const auto& e : m_snap.entries)
        if (e.ok)
            for (const auto& d : e.plugins)
                if (!instrumentsOnly || d.instrument) out.push_back(d);
    std::sort(out.begin(), out.end(), [](const host::PluginDesc& a, const host::PluginDesc& b) {
        return Lower(a.name) != Lower(b.name) ? Lower(a.name) < Lower(b.name) : a.format < b.format;
    });
    return out;
}

std::optional<host::PluginDesc> PluginRegistry::Find(host::Format format, const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    LoadCacheLocked();
    for (const auto& e : m_snap.entries)
        if (e.ok)
            for (const auto& d : e.plugins)
                if (d.format == format && d.id == id) return d;
    return std::nullopt;
}

} // namespace scc
