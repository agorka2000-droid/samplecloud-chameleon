#pragma once
// Installing free synths from their authors' release files. sample.cloud says which exact files
// (GET /v1/plugin-products, "installs"); they come from the author's GitHub releases, and a file
// whose SHA-256 differs is thrown away. Zip files go into the user's own plug-in folders, which
// needs no administrator; a disk image or an installer is opened for the user to finish, never run
// silently.

#include "synth_build.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace scc
{

/// Shared by every Chameleon in the process; one synth at a time, the others wait.
class SynthInstaller
{
public:
    static SynthInstaller& Instance();

    enum class Stage
    {
        Waiting,
        Downloading,
        Installing, ///< unpacking, copying and trying the plug-in
        Done,
        Opened, ///< the author's installer is open: the user finishes there
        Failed,
    };
    struct State
    {
        Stage stage = Stage::Waiting;
        int64_t done = 0, total = 0; ///< bytes
        std::string error;
        bool Busy() const { return stage == Stage::Waiting || stage == Stage::Downloading || stage == Stage::Installing; }
    };

    void Start(const std::string& slug, const SynthBuild& build);
    /// Before its files are copied; afterwards it finishes.
    void Cancel(const std::string& slug);
    /// By product slug: the installs of this session.
    std::map<std::string, State> Read();
    /// Stops the thread (main thread; never from DllMain). Start() starts it again.
    void Shutdown();
    ~SynthInstaller();

private:
    struct Job
    {
        std::string slug;
        SynthBuild build;
    };
    SynthInstaller() = default;
    void Run();
    /// What went wrong, or "".
    std::string Install(const Job& job);
    void Set(const std::string& slug, Stage stage);

    std::mutex m_mutex;
    std::deque<Job> m_jobs;
    std::map<std::string, State> m_states;
    std::string m_current;
    bool m_running = false;
    std::thread m_thread;
    std::atomic<bool> m_quit{false}, m_cancel{false};
};

} // namespace scc
