#pragma once
// McpHub: Chameleon's MCP tools (mcp_server.h carries them). A language model lists the hosted
// synth's parameters, sets them, renders notes with a second instance of the synth and gets the
// sound back as numbers and pictures (host/sound_analysis.h), keeps snapshots to compare, and
// picks the synth.
//
// One hub per process. Every Chameleon instance registers; a call names one by its number
// ("instance"), or goes to the default one (the only one, or the one whose editor is open, or the
// newest). Main thread only: instances call Pump from their idle timer.

#include "host/hosted_plugin.h"
#include "host/preview_render.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace scc
{

class ChameleonPlugin;
struct UploadConfig;

class McpHub
{
public:
    static McpHub& Instance();

    void Register(ChameleonPlugin* plugin);
    /// Ends the instance's work (its renders) and answers its calls. The last one stops the server.
    void Unregister(ChameleonPlugin* plugin);
    /// Starts or stops the server to match the settings (after the Settings page changed them).
    void ApplySettings();
    /// Takes the server's calls and moves the running ones on.
    void Pump();

    /// The tools/list array and the server's instructions.
    static nlohmann::json Tools();
    static const char* Instructions();

private:
    McpHub() = default;

    using Clock = std::chrono::steady_clock;
    using Reply = std::function<void(nlohmann::json)>;

    /// A second instance of an instance's synth that renders on its own thread.
    struct Renderer
    {
        std::unique_ptr<host::HostedPlugin> plugin;
        std::string key; ///< which plugin it is (format, path, id)
        std::thread thread;
        std::atomic<bool> finished{false};
        std::atomic<bool> cancel{false};
        bool busy = false;
        int rate = 48000; ///< what it runs at: the DAW's rate
        std::string id;       ///< the render it is making
        nlohmann::json info;  ///< written by the thread until finished: the result as JSON
        nlohmann::json images; ///< and its picture content items
        ~Renderer();
    };

    /// One render: what to play, on which state, with which changes for this render only.
    struct RenderJob
    {
        std::string label;
        std::vector<host::Note> notes;
        double tail = 2.0;
        bool spectrogram = true, spectrum = true;
        std::vector<uint8_t> state;   ///< the whole state the render instance starts from
        std::string container;        ///< the profile's, for edits
        std::vector<std::pair<std::string, nlohmann::json>> edits; ///< own-state path -> value
        std::vector<host::ParamChange> overrides;
        bool fresh = false;           ///< a new render instance
        int batchIndex = 0;
        nlohmann::json applied = nlohmann::json::object(); ///< what was changed, for the result
        std::string compareId, comparePath;
        nlohmann::json compareAnalysis;
    };

    /// A render kept for read_render, compare and the MCP resources.
    struct RenderRecord
    {
        std::string id, label, path, synth;
        nlohmann::json analysis;
    };

    struct Entry
    {
        uint32_t id = 0;
        ChameleonPlugin* plugin = nullptr;
        std::unique_ptr<Renderer> renderer;
        std::map<std::string, std::vector<uint8_t>> snapshots;
        /// Parameters the model set since the synth or its preset changed: a render applies their
        /// live values on top of the saved state (a VST3 processor that is not running has not
        /// had them yet).
        std::set<uint32_t> touched;
        const void* touchedFor = nullptr; ///< the hosted plugin and preset path they belong to
        std::string touchedPreset;
        uint64_t renders = 0;
    };

    /// A call that is not done yet: step runs on every Pump until it returns true.
    struct Op
    {
        uint32_t instance = 0;
        Clock::time_point deadline;
        std::function<bool(bool timedOut)> step;
        Reply reply;
    };

    void Dispatch(const std::string& name, const nlohmann::json& args, Reply reply);
    Entry* Find(const nlohmann::json& args, std::string& error);
    Entry* ById(uint32_t id);
    void Touched(Entry& e, const std::vector<uint32_t>& ids);

    nlohmann::json GetStatus();
    nlohmann::json ListSynths(const nlohmann::json& args);
    nlohmann::json LoadSynth(Entry& e, const nlohmann::json& args);
    nlohmann::json ListParameters(Entry& e, const nlohmann::json& args);
    void SetParameters(Entry& e, const nlohmann::json& args, Reply reply);
    void Render(Entry& e, const nlohmann::json& args, Reply reply);
    nlohmann::json Snapshot(Entry& e, const nlohmann::json& args);
    nlohmann::json SetPresetName(Entry& e, const nlohmann::json& args);
    nlohmann::json DescribePatch(Entry& e, const nlohmann::json& args);
    void EditCollection(Entry& e, const nlohmann::json& args, Reply reply);
    nlohmann::json DumpState(Entry& e, const nlohmann::json& args);
    nlohmann::json ListAssets(Entry& e, const nlohmann::json& args);
    void SetAsset(Entry& e, const nlohmann::json& args, Reply reply);
    nlohmann::json ReadAsset(Entry& e, const nlohmann::json& args);
    void SetStateValues(Entry& e, const nlohmann::json& args, Reply reply);
    nlohmann::json ExportState(Entry& e, const nlohmann::json& args);
    void ImportState(Entry& e, const nlohmann::json& args, Reply reply);
    // sample.cloud: its catalog of synths with presets, the preset search, getting a preset
    void ListCloudSynths(Entry& e, const nlohmann::json& args, Reply reply);
    void SearchCloudPresets(Entry& e, const nlohmann::json& args, Reply reply);
    void ListMyCloudPresets(Entry& e, const nlohmann::json& args, Reply reply);
    void SetCloudPresetTags(Entry& e, const nlohmann::json& args, Reply reply);
    /// Uploads the hosted synth's current sound as the Upload page does (ChameleonPlugin::StartUpload),
    /// replying when sample.cloud has it, or with how far it got after ~100 s; status: true only reports.
    void UploadPreset(Entry& e, const nlohmann::json& args, Reply reply);
    /// Writes the fields an assistant gives into the instance's Upload page (title, category, tags,
    /// ...), checked against sample.cloud's upload config; the user confirms and uploads.
    void FillUploadForm(Entry& e, const nlohmann::json& args, Reply reply);
    /// Where the instance's last upload stands: none, rendering, uploading, done or failed.
    nlohmann::json UploadStatus(Entry& e);
    /// Runs then with sample.cloud's upload config, loaded fresh (waiting up to 30 s); throws, as the
    /// tool's error, when the user is signed out, cannot upload or has no confirmed email address.
    void WithUploadConfig(Entry& e, Reply reply, std::function<void(Entry& e, const UploadConfig& c, Reply reply)> then);
    void LoadCloudPreset(Entry& e, const nlohmann::json& args, Reply reply);
    /// Runs then() once the instance has the list of sample.cloud's synths (loading it if needed).
    void WithProducts(Entry& e, Reply reply, std::function<void(Entry& e, Reply reply)> then);
    /// Runs then once the phrases are fresh from sample.cloud (GET /v1/phrases, at most every
    /// 10 minutes); without an answer in a few seconds, with the phrases it has (phrase_book.h).
    /// Runs then once the phrases and synth profiles sample.cloud serves are fresh (fetched at most
    /// every 10 min, a minute apart after a failure, waiting up to 5 s), or with what there is.
    void WithCloudData(Entry& e, Reply reply, std::function<void(Entry& e, Reply reply)> then);
    /// What a change makes of the state the synth gives back after LoadAndCheck loaded it: the
    /// reply's result, or null while the change is not there yet. With last true it has to decide
    /// (restoring the synth's state itself when the change did not hold, and throwing).
    using ReadBack = std::function<nlohmann::json(Entry& e, const std::vector<uint8_t>& now, bool last)>;
    /// Loads own into the hosted synth, then replies with check's result. Some synths take a state
    /// only on their next audio block (Surge XT while audio runs), so while check returns null the
    /// state is read again on later ticks, for up to 2 s.
    /// what: names the sound in a message box the synth may show (empty: the patch's own name).
    void LoadAndCheck(Entry& e, const std::vector<uint8_t>& own, Reply reply, ReadBack check, const std::string& what = {}, bool checkTypes = true);
    /// Runs work on a worker thread (it may block on the network) and replies with its result
    /// as tool content; a thrown error becomes the tool's error.
    void InBackground(uint32_t instance, Reply reply, std::function<nlohmann::json()> work, int timeoutMs = 60000);

    /// Waits until the audio thread played the instance's queued parameter values (or they were
    /// flushed), then runs then(). timeoutMs: then() runs anyway, with timedOut = true.
    void AfterApplied(Entry& e, Reply reply, std::function<void(bool timedOut, Reply reply)> then, int timeoutMs = 1500);
    /// The common render arguments (notes or phrase, tail, images) into job.
    static void RenderArgs(const nlohmann::json& args, RenderJob& job, bool batch);
    /// A variation (snapshot, preset, assets, bypass, state_values, overrides, fresh_instance,
    /// compare_to) into job; throws on what does not fit.
    void PrepareRender(Entry& e, const nlohmann::json& variation, RenderJob& job);
    bool StartRender(Entry& e, RenderJob& job, std::string& error);
    /// Renders jobs one after another and replies: one render's content, or a batch table.
    void RunRenders(Entry& e, std::vector<RenderJob> jobs, bool batch, Reply reply);
    void RenderBatch(Entry& e, const nlohmann::json& args, Reply reply);
    nlohmann::json ReadRender(const nlohmann::json& args);
    nlohmann::json CompareRenders(const nlohmann::json& args);
    /// Sends a render (or the current sound, rendered first) to sample.cloud's POST
    /// /v1/audio/analyze (listen.h): tags from the nearest catalog sounds and similar sounds and presets.
    void Listen(Entry& e, const nlohmann::json& args, Reply reply);
    const RenderRecord* FindRender(const std::string& id) const;

    std::vector<RenderRecord> m_renders; ///< the newest last
    uint64_t m_renderCount = 0;

    std::vector<std::unique_ptr<Entry>> m_entries;
    std::vector<Op> m_ops;
    Clock::time_point m_phrasesAsked{}; ///< when WithCloudData last asked sample.cloud for the phrases and profiles
    uint32_t m_nextId = 1;
    bool m_toolsSet = false;
};

} // namespace scc
