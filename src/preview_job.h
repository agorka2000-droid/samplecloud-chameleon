#pragma once
// PreviewJob: the audio preview of a preset a user uploads. A second instance of the synth applies
// the saved preset file (which also proves the file works) and plays the catalog's preview phrase
// on a thread of its own, so the DAW and the instance it plays are not held up.
//
// Threads: Start, Tick, Cancel and the destructor on the main thread; the instance's main-thread
// work (Idle) runs from Tick while the render thread processes.

#include "host/hosted_plugin.h"
#include "host/preview_render.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace scc
{

class PreviewJob
{
public:
    struct Result
    {
        std::vector<uint8_t> wav; ///< 48 kHz stereo float32; empty when silent
        bool silent = false;      ///< the preset made no sound on the phrase
        double seconds = 0.0;
        std::string error; ///< non-empty: no preview could be made
    };

    PreviewJob() = default;
    ~PreviewJob();
    PreviewJob(const PreviewJob&) = delete;
    PreviewJob& operator=(const PreviewJob&) = delete;

    /// Loads another instance of the plugin, applies the preset file and starts playing the phrase
    /// (host::IsPreviewPhrase) at root. False and error if the plugin or the file would not load.
    /// rate: the DAW's (some synths share it between instances through globals)
    bool Start(const host::PluginDesc& desc, const std::string& presetPath, const std::string& phrase, int root, int rate, std::string& error);
    /// Call often (every ~16 ms): the instance's main-thread work, and the end of the job.
    void Tick();
    void Cancel();
    bool Running() const { return m_plugin != nullptr; }
    /// Once, after the job ended.
    std::optional<Result> Take();

    static constexpr int kRate = 48000;
    static constexpr int kBlock = 512;

private:
    void Finish();

    std::unique_ptr<host::HostedPlugin> m_plugin;
    std::thread m_thread;
    std::atomic<bool> m_finished{false};
    std::atomic<bool> m_cancel{false};
    std::string m_phrase;
    int m_root = 48;
    int m_rate = kRate;
    host::PhraseResult m_render; ///< written by the render thread until m_finished
    std::optional<Result> m_result;
};

} // namespace scc
