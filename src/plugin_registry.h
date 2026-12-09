#pragma once
// PluginRegistry: the plugins installed on this computer, shared by every Chameleon instance in the
// process. A background thread walks the CLAP and VST3 folders and scans each new or changed module
// in a separate process (scan_process.h), so a plugin that crashes while it loads takes only the
// scanner down and goes on the block list. Results are kept in <data>/chameleon/plugins.json.

#include "host/hosted_plugin.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace scc
{

/// ScanEntry::error of Chameleon's own modules: they are not offered, listed or scanned again.
inline constexpr const char* kSelfModuleError = "SampleCloud Chameleon itself";

struct ScanEntry
{
    std::string path; ///< module file or bundle, UTF-8
    host::Format format = host::Format::Clap;
    int64_t size = 0;
    int64_t mtime = 0;
    bool ok = false;
    std::string error; ///< why it is blocked (crashed, timed out, not a plugin)
    std::vector<host::PluginDesc> plugins;
};

class PluginRegistry
{
public:
    static PluginRegistry& Instance();

    /// Starts a scan unless one runs. Without force, only the first call in a process scans.
    /// retryFailed: scan blocked modules again too.
    void Scan(bool force = false, bool retryFailed = false);
    /// Stops the scan thread (main thread; never from DllMain). Scan() starts it again.
    void Shutdown();

    struct Snapshot
    {
        bool scanning = false;
        bool scannedOnce = false; ///< a scan finished in this process
        int done = 0, total = 0;
        std::string current; ///< the module being scanned
        uint64_t generation = 0; ///< grows whenever the entries change
        std::vector<ScanEntry> entries;
    };
    Snapshot Read();
    uint64_t Generation();

    /// Every plugin class that scanned fine (instrumentsOnly: synths and samplers).
    std::vector<host::PluginDesc> Plugins(bool instrumentsOnly);
    std::optional<host::PluginDesc> Find(host::Format format, const std::string& id);

    /// The folders scanned for this format (standard ones, CLAP_PATH, then the user's).
    static std::vector<std::string> Folders(host::Format format);
    static std::string CacheFilePath();

    ~PluginRegistry();

private:
    PluginRegistry() = default;
    void Run(bool retryFailed);
    void LoadCacheLocked();
    void SaveCacheLocked();

    std::mutex m_mutex;
    Snapshot m_snap;
    bool m_cacheLoaded = false;
    bool m_started = false;
    std::thread m_thread;
    std::atomic<bool> m_quit{false};
};

} // namespace scc
