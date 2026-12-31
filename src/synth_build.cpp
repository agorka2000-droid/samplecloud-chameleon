#include "synth_build.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>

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
constexpr int64_t kMaxFileBytes = 1000000000;

std::string Lower(std::string s)
{
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string Text(const nlohmann::json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

bool StartsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool IsSha256(const std::string& s)
{
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
} // namespace

std::string DownloadFileName(const std::string& url)
{
    const std::string name = url.substr(url.rfind('/') + 1);
    const bool plain = !name.empty() && name[0] != '.' && name[0] != '-' &&
                       std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '-' || c == '_'; });
    return plain ? name : std::string();
}

int64_t SynthBuild::Size() const
{
    int64_t n = 0;
    for (const auto& f : files) n += f.size;
    return n;
}

const char* ThisOs()
{
#ifdef _WIN32
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

std::optional<SynthBuild> ParseSynthBuild(const nlohmann::json& installs, const std::string& os, bool local)
{
    if (!installs.is_array()) return std::nullopt;
    for (const auto& x : installs)
    {
        if (!x.is_object() || Text(x, "os") != os) continue;
        SynthBuild b;
        b.version = Text(x, "version");
        b.license = Text(x, "license");
        const std::string kind = Text(x, "kind");
        if (kind != "plugins" && kind != "installer") return std::nullopt; // a kind of a later version
        b.installer = kind == "installer";
        const auto files = x.find("files");
        if (files == x.end() || !files->is_array() || files->empty() || (b.installer && files->size() != 1)) return std::nullopt;
        for (const auto& f : *files)
        {
            if (!f.is_object()) return std::nullopt;
            SynthBuild::File file{Text(f, "url"), Text(f, "sha256"), 0};
            if (const auto n = f.find("size"); n != f.end() && n->is_number_integer()) file.size = n->get<int64_t>();
            if (!StartsWith(file.url, "https://github.com/") && !(local && StartsWith(file.url, "http://127.0.0.1:"))) return std::nullopt;
            const std::string ext = Lower(fs::path(DownloadFileName(file.url)).extension().string());
            const bool opens = os == "windows" ? ext == ".exe" : ext == ".dmg" || ext == ".pkg";
            if (b.installer ? !opens : ext != ".zip") return std::nullopt;
            if (!IsSha256(file.sha256) || file.size <= 0 || file.size > kMaxFileBytes) return std::nullopt;
            b.files.push_back(std::move(file));
        }
        return b;
    }
    return std::nullopt;
}

std::vector<fs::path> FindPluginModules(const fs::path& folder)
{
    std::vector<fs::path> out;
    std::error_code ec;
    fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec))
    {
        std::error_code type;
        const bool dir = it->is_directory(type);
        if (dir && it->path().filename() == "__MACOSX") // Finder's side files, named like the plug-ins
        {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_symlink(type) || UserPluginFolder(it->path()).empty()) continue;
        if (dir) it.disable_recursion_pending();
        out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

fs::path UserPluginFolder(const fs::path& module)
{
    const std::string ext = Lower(module.extension().u8string());
#ifdef _WIN32
    const char* sub = ext == ".clap" ? "CLAP" : ext == ".vst3" ? "VST3" : nullptr;
    wchar_t local[32768];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
    if (!sub || n == 0 || n >= 32768) return {};
    return fs::path(std::wstring(local, n)) / "Programs" / "Common" / sub;
#else
    const char* home = std::getenv("HOME");
    if (!home || !*home) return {};
#ifdef __APPLE__
    const char* sub = ext == ".clap" ? "CLAP" : ext == ".vst3" ? "VST3" : ext == ".component" ? "Components" : nullptr;
    return sub ? fs::path(home) / "Library/Audio/Plug-Ins" / sub : fs::path();
#else
    const char* sub = ext == ".clap" ? ".clap" : ext == ".vst3" ? ".vst3" : nullptr;
    return sub ? fs::path(home) / sub : fs::path();
#endif
#endif
}

std::string PlacePluginModules(const std::vector<fs::path>& modules, fs::path (*folderOf)(const fs::path&), std::vector<fs::path>& placed)
{
    placed.clear();
    std::string error;
    std::error_code ec;
    for (const auto& m : modules)
        if (const fs::path to = folderOf(m) / m.filename(); fs::exists(to, ec)) return to.u8string() + " is there already. Remove it to install this one.";
    for (const auto& m : modules)
    {
        const fs::path folder = folderOf(m), to = folder / m.filename();
        // under another name first: a host that looks now must not find half a plug-in
        fs::path part = to;
        part += ".part";
        fs::create_directories(folder, ec);
        if (!ec) fs::remove_all(part, ec);
        if (!ec) fs::copy(m, part, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        if (!ec) fs::rename(part, to, ec);
        if (!ec)
        {
            placed.push_back(to);
            continue;
        }
        error = "Could not write " + to.u8string() + ": " + ec.message();
        fs::remove_all(part, ec);
        for (const auto& p : placed) fs::remove_all(p, ec);
        placed.clear();
        break;
    }
    return error;
}

} // namespace scc
