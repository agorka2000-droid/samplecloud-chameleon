#include "settings.h"

#include <samplecloud/library.h>
#include <samplecloud/paths.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>

namespace fs = std::filesystem;
namespace sc = samplecloud;

namespace scc
{

namespace
{
std::mutex g_mutex;
std::optional<Settings> g_cache;

fs::path FilePath() { return sc::LocalLibrary::DefaultRoot().parent_path() / "chameleon" / "chameleon.ini"; }
fs::path PlayerFilePath() { return sc::LocalLibrary::DefaultRoot().parent_path() / "player.ini"; }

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
    std::string out = "# SampleCloud Chameleon settings\n";
    for (const auto& f : s.pluginFolders) out += "plugin_folder=" + f + "\n";
    if (!s.theme.empty()) out += "theme=" + s.theme + "\n";
    if (!s.preferFormat.empty()) out += "prefer_format=" + s.preferFormat + "\n";
    if (s.synthsFolded) out += "synths_folded=1\n";
    out += std::string("mcp_enabled=") + (s.mcpEnabled ? "1" : "0") + "\n";
    out += "mcp_port=" + std::to_string(s.mcpPort) + "\n";
    if (!s.mcpToken.empty()) out += "mcp_token=" + s.mcpToken + "\n";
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
        if (key == "plugin_folder")
            s.pluginFolders.push_back(value);
        else if (key == "theme")
            s.theme = value;
        else if (key == "prefer_format")
            s.preferFormat = value;
        else if (key == "synths_folded")
            s.synthsFolded = value == "1";
        else if (key == "mcp_enabled")
            s.mcpEnabled = value == "1";
        else if (key == "mcp_port")
        {
            const int port = std::atoi(value.c_str());
            if (port > 0 && port < 65536) s.mcpPort = port;
        }
        else if (key == "mcp_token")
            s.mcpToken = value;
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
    // the library folder SampleCloud Player uses (its setting, else the default)
    std::ifstream in(PlayerFilePath(), std::ios::binary);
    std::string line;
    while (in && std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("library=", 0) == 0 && line.size() > 8) return line.substr(8);
    }
    return DefaultLibraryRoot();
}

std::string SettingsFilePath() { return sc::PathToUtf8(FilePath()); }

} // namespace scc
