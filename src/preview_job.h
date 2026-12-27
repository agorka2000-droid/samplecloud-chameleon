#pragma once
// PreviewJob: the audio of a preset a user uploads: its preview and the other renders the server asks
// for (a long note...). For each, another instance of the synth applies the saved preset file (which
// also proves the file works) and plays the phrase on a thread of its own, so the DAW and the
// instance it plays are not held up; a fresh instance each time, as the server renders them, so no
// render hears the tail of the one before.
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
    /// One render to make: its name ("preview", "note"...), its phrase at root and the notes it plays
    /// (as sample.cloud sent them; empty: Chameleon's own copy of the phrase), then a release tail of
    /// at most tailMax seconds. tempo: the transport's, for notes.
    struct Spec
    {
        std::string name, phrase;
        int root = 48;
        std::vector<host::Note> notes;
        double tailMax = 2.0;
        double tempo = 120.0;
    };
    struct Rendered
    {
        Spec spec;
        std::vector<uint8_t> wav; ///< stereo float32 at the DAW's rate; empty when silent
        bool silent = false;      ///< the preset made no sound on the phrase
        double seconds = 0.0;
        std::string error; ///< non-empty: this render could not be made (a later one only)
    };
    struct Result
    {
        std::vector<Rendered> renders; ///< in the order asked, the first is the preview
        std::string error;             ///< non-empty: the first render could not be made, or cancelled
    };

    PreviewJob() = default;
    ~PreviewJob();
    PreviewJob(const PreviewJob&) = delete;
    PreviewJob& operator=(const PreviewJob&) = delete;

    /// Loads another instance of the plugin, applies the preset file and starts playing the first
    /// spec's phrase; the others follow, one after another. False and error if the plugin or the
    /// file would not load. rate: the DAW's (some synths share it between instances through globals)
    bool Start(const host::PluginDesc& desc, const std::string& presetPath, std::vector<Spec> specs, int rate, std::string& error);
    /// Call often (every ~16 ms): the instance's main-thread work, and the end of the job.
    void Tick();
    void Cancel();
    bool Running() const { return m_plugin != nullptr; }
    /// Once, after the job ended.
    std::optional<Result> Take();

    static constexpr int kRate = 48000;
    static constexpr int kBlock = 512;

private:
    bool StartOne(std::string& error);
    void FinishOne();

    std::unique_ptr<host::HostedPlugin> m_plugin;
    std::thread m_thread;
    std::atomic<bool> m_finished{false};
    std::atomic<bool> m_cancel{false};
    host::PluginDesc m_desc;
    std::string m_presetPath;
    std::vector<Spec> m_specs;
    size_t m_index = 0; ///< the spec being rendered
    std::vector<Rendered> m_done;
    int m_rate = kRate;
    host::PhraseResult m_render; ///< written by the render thread until m_finished
    std::optional<Result> m_result;
};

} // namespace scc
