#pragma once
// A synth build Chameleon can install (synth_installer.h): reading what sample.cloud lists, and
// putting the plug-ins of an unpacked archive into the user's own plug-in folders.

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace scc
{

/// A build of a synth for this system.
struct SynthBuild
{
    struct File
    {
        std::string url, sha256;
        int64_t size = 0;
    };
    std::string version, license;
    bool installer = false; ///< one file to open (.exe; .dmg or .pkg on macOS); else zip files with plug-ins
    std::vector<File> files;

    int64_t Size() const;
};

/// The file's own name in the address; empty if it is not a plain one.
std::string DownloadFileName(const std::string& url);
/// "windows", "macos" or "linux".
const char* ThisOs();
/// The build for os among a product's "installs"; nullopt when there is none, or any part of it is
/// not as it must be (a host other than GitHub, no hash). local: files of a server on this computer
/// will do too (development).
std::optional<SynthBuild> ParseSynthBuild(const nlohmann::json& installs, const std::string& os, bool local);

/// The plug-ins in an unpacked archive: .clap, .vst3 and, on macOS, .component; bundles are not entered.
std::vector<std::filesystem::path> FindPluginModules(const std::filesystem::path& folder);
/// Where a plug-in of this kind (its extension) goes for this user only; empty if nowhere.
std::filesystem::path UserPluginFolder(const std::filesystem::path& module);
/// Copies the plug-ins into folderOf(module) each, all or none; one that is there already is not
/// replaced. Returns what went wrong, or "" and the new paths in placed.
std::string PlacePluginModules(const std::vector<std::filesystem::path>& modules, std::filesystem::path (*folderOf)(const std::filesystem::path&),
                               std::vector<std::filesystem::path>& placed);

} // namespace scc
