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
        nlohmann::json result; ///< written by the thread until finished
        ~Renderer();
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
    nlohmann::json EditCollection(Entry& e, const nlohmann::json& args);
    nlohmann::json DumpState(Entry& e, const nlohmann::json& args);
    nlohmann::json ListAssets(Entry& e, const nlohmann::json& args);
    nlohmann::json SetAsset(Entry& e, const nlohmann::json& args);
    nlohmann::json ReadAsset(Entry& e, const nlohmann::json& args);
    nlohmann::json SetStateValues(Entry& e, const nlohmann::json& args);
    nlohmann::json ExportState(Entry& e, const nlohmann::json& args);
    nlohmann::json ImportState(Entry& e, const nlohmann::json& args);

    /// Waits until the audio thread played the instance's queued parameter values (or they were
    /// flushed), then runs then(). timeoutMs: then() runs anyway, with timedOut = true.
    void AfterApplied(Entry& e, Reply reply, std::function<void(bool timedOut, Reply reply)> then, int timeoutMs = 1500);
    bool StartRender(Entry& e, const std::vector<host::Note>& notes, double tailMax, bool spectrogram, bool spectrum, std::string& error);

    std::vector<std::unique_ptr<Entry>> m_entries;
    std::vector<Op> m_ops;
    uint32_t m_nextId = 1;
    bool m_toolsSet = false;
};

} // namespace scc
