#pragma once
// Chameleon settings shared by every instance and project, in
// <sample.cloud data folder>/chameleon/chameleon.ini, UTF-8 "key=value" lines. Downloads go to the
// sample.cloud library that SampleCloud Player and the command-line client use too.

#include <string>
#include <vector>

namespace scc
{

struct Settings
{
    std::vector<std::string> pluginFolders; ///< scanned besides the standard CLAP / VST3 folders
    std::string theme;                      ///< Theme id; empty = the default
    std::string preferFormat;               ///< "clap" (default) or "vst3": which to load when both are installed
    bool synthsFolded = false;              ///< the browser's list of synths is folded to one line

    // the MCP server (mcp/mcp_server.h): language models drive the hosted synth through it
    bool mcpEnabled = false;
    int mcpPort = 8767;
    std::string mcpToken; ///< bearer token clients send; made on first enable
};

Settings GetSettings();
bool SetSettings(const Settings& s);

/// Where downloads go: SampleCloud Player's library setting, or the default library.
std::string EffectiveLibraryRoot();
std::string DefaultLibraryRoot();
std::string SettingsFilePath();

std::string SerializeSettings(const Settings& s);
Settings ParseSettings(const std::string& text);

} // namespace scc
