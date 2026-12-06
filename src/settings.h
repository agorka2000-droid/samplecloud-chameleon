#pragma once
// Player settings shared by every instance and project: where downloads go, where to look for
// SFZ instruments, the editor theme. Kept in <sample.cloud data folder>/player.ini (next to the
// default library), UTF-8 "key=value" lines.

#include <string>
#include <vector>

namespace scp
{

struct Settings
{
    std::string libraryRoot;              ///< downloads; empty = the default library
    std::vector<std::string> sampleFolders; ///< searched for .sfz besides the library
    std::string theme;                    ///< Theme id; empty = the default
    std::string midiCcMode;               ///< what MIDI learn expects (CcModeKey); empty = absolute
};

/// The current settings (read from disk once, then cached for the process).
Settings GetSettings();
/// Stores the settings for every instance and writes them to disk. False if the file could not
/// be written (the new settings still apply in this process).
bool SetSettings(const Settings& s);

/// Where downloads go: the setting, or the default library.
std::string EffectiveLibraryRoot();
std::string DefaultLibraryRoot();
/// Where the settings file is.
std::string SettingsFilePath();

/// Text form of the settings file (public for tests).
std::string SerializeSettings(const Settings& s);
Settings ParseSettings(const std::string& text);

} // namespace scp
