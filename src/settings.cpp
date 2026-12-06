#include "settings.h"

#include <samplecloud/library.h>
#include <samplecloud/paths.h>

#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>

namespace fs = std::filesystem;
namespace sc = samplecloud;

namespace scp
{

namespace
{
std::mutex g_mutex;
std::optional<Settings> g_cache;

fs::path FilePath() { return sc::LocalLibrary::DefaultRoot().parent_path() / "player.ini"; }

Settings Load()
{
    std::ifstream in(FilePath(), std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ParseSettings(ss.str());
}
} // namespace

std::string SerializeSettings(const Settings& s)
{
    std::string out = "# SampleCloud Player settings\n";
    if (!s.libraryRoot.empty()) out += "library=" + s.libraryRoot + "\n";
    for (const auto& f : s.sampleFolders) out += "folder=" + f + "\n";
    if (!s.theme.empty()) out += "theme=" + s.theme + "\n";
    if (!s.midiCcMode.empty()) out += "midi_cc_mode=" + s.midiCcMode + "\n";
    return out;
}

Settings ParseSettings(const std::string& text)
{
    Settings s;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (value.empty()) continue;
        if (key == "library")
            s.libraryRoot = value;
        else if (key == "folder")
            s.sampleFolders.push_back(value);
        else if (key == "theme")
            s.theme = value;
        else if (key == "midi_cc_mode")
            s.midiCcMode = value;
    }
    return s;
}

Settings GetSettings()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_cache) g_cache = Load();
    return *g_cache;
}

bool SetSettings(const Settings& s)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cache = s;
    std::error_code ec;
    fs::create_directories(FilePath().parent_path(), ec);
    const fs::path tmp = fs::path(FilePath()).concat(".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << SerializeSettings(s);
        if (!out) return false;
    }
    fs::rename(tmp, FilePath(), ec);
    return !ec;
}

std::string DefaultLibraryRoot() { return sc::PathToUtf8(sc::LocalLibrary::DefaultRoot()); }

std::string EffectiveLibraryRoot()
{
    const Settings s = GetSettings();
    return s.libraryRoot.empty() ? DefaultLibraryRoot() : s.libraryRoot;
}

std::string SettingsFilePath() { return sc::PathToUtf8(FilePath()); }

} // namespace scp
