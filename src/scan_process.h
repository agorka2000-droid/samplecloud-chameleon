#pragma once
// Scanning one plugin module in a child process.
//
// Windows plugins: the child is rundll32.exe running SccScanW, an export of Chameleon's own module
// (clap_entry.cpp), so the plugin ships as one file. The Windows standalone app runs scc-scan.exe
// next to it; on macOS every bundle carries scc-scan in Contents/Helpers. Tests pass exePath.

#include "host/hosted_plugin.h"

#include <atomic>
#include <string>
#include <vector>

namespace scc
{

struct ScanResult
{
    bool ok = false;
    std::string error;
    std::vector<host::PluginDesc> plugins;
};

/// Runs the scan of one module in a child process, waits up to timeoutMs. cancel (optional): stops
/// waiting and ends the child. exePath (optional): run this scanner executable (scc-scan) instead of
/// rundll32 with this module.
ScanResult ScanInChildProcess(host::Format format, const std::string& utf8Path, int timeoutMs,
                              const std::atomic<bool>* cancel = nullptr, const std::string& exePath = {});

/// The child's side: describes the module and writes the JSON answer to outPath. Returns the exit code.
int RunScanChild(const std::string& format, const std::string& modulePath, const std::string& outPath);

/// JSON form of a scan answer (shared with scc-scan).
std::string ScanResultJson(const std::vector<host::PluginDesc>& plugins, const std::string& error);
bool ParseScanResultJson(const std::string& text, ScanResult& out);

} // namespace scc
