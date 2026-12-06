#pragma once
// SampleCloud Chameleon: a CLAP instrument that hosts another plugin (CLAP or VST3) and applies
// sample.cloud presets to it.
//
// Threads (CLAP terms): main thread = host UI thread (gui, state, activate, loading plugins);
// audio thread = process(). The hosted plugin is swapped on the main thread under m_audioMutex,
// which the audio thread only try-locks: it never waits, it outputs silence for that block.

#include "chameleon_state.h"
#include "host/hosted_plugin.h"

#include <clap/clap.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace scc
{

class CloudSession;
class EditorWindow;
struct PluginProduct;

class ChameleonPlugin
{
public:
    static const clap_plugin_descriptor* Descriptor();
    static const clap_plugin* Create(const clap_host* host);

    enum class View
    {
        Browse, ///< the preset browser
        Plugin, ///< the hosted plugin's own editor under the top bar
    };

    // ---- used by the editor (main thread) ----
    /// Loads a plugin in place of the hosted one (its preset is forgotten). False and error if it
    /// cannot be loaded.
    bool LoadHosted(const host::PluginDesc& desc, std::string& error);
    void UnloadHosted();
    host::HostedPlugin* Hosted() { return m_hosted.get(); }
    /// The plugin a project asked for that is not here (or failed to load); empty name if none.
    const host::PluginDesc& Missing() const { return m_missing.plugin; }
    const std::string& MissingReason() const { return m_missingReason; }

    /// Applies a preset file to the hosted plugin. False and error if it did not take it.
    bool ApplyPreset(const PresetInfo& preset, std::string& error);
    const PresetInfo& Preset() const { return m_preset; }

    /// The last thing that happened, for the status line (a preset applied, a load that failed).
    const std::string& StatusText() const { return m_status; }
    bool StatusIsError() const { return m_statusError; }
    void SetStatus(std::string text, bool error);

    /// The sample.cloud side of this instance, created on first use.
    CloudSession& Cloud();
    CloudSession* CloudIfStarted() { return m_cloud.get(); }

    View CurrentView() const { return m_view; }
    void SetView(View v);

    /// Main-thread work: the hosted plugin's callbacks and timers, finished downloads. Driven by a
    /// timer of the instance and by clap on_main_thread.
    void Idle();

    double GuiScale() const { return m_guiScale; }
    /// Height of the editor's top bar in physical pixels.
    uint32_t BarHeight() const;

    /// The editor window tells the plugin its child container for the hosted editor is there.
    void OnEditorWindowReady();

private:
    explicit ChameleonPlugin(const clap_host* host);
    ~ChameleonPlugin();

    // clap_plugin
    bool Init();
    bool Activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames);
    void Deactivate();
    bool StartProcessing();
    void StopProcessing();
    void Reset();
    clap_process_status Process(const clap_process* process);
    const void* GetExtension(const char* id);
    uint32_t LatencyGet() const { return m_reportedLatency; }

    // state
    bool StateSave(const clap_ostream* stream);
    bool StateLoad(const clap_istream* stream);
    void MarkDirty();

    // gui
    bool GuiCreate(const char* api, bool isFloating);
    void GuiDestroy();
    bool GuiSetScale(double scale);
    bool GuiGetSize(uint32_t* width, uint32_t* height);
    bool GuiCanResize();
    bool GuiAdjustSize(uint32_t* width, uint32_t* height);
    bool GuiSetSize(uint32_t width, uint32_t height);
    bool GuiSetParent(const clap_window* window);
    bool GuiShow();
    bool GuiHide();

    /// Puts a loaded (not yet active) plugin in place of the current one.
    void Swap(std::unique_ptr<host::HostedPlugin> next);
    void WireCallbacks(host::HostedPlugin& p);
    void OpenHostedEditor();
    void CloseHostedEditor();
    /// The size the editor wants for the current view (physical pixels).
    void PreferredSize(uint32_t& w, uint32_t& h) const;
    void RequestEditorSize();
    void LayoutEditor();
    void RestartHosted();
    void CheckLatency();

    static ChameleonPlugin* From(const clap_plugin* p) { return static_cast<ChameleonPlugin*>(p->plugin_data); }
    friend struct ChameleonCallbacks;

    clap_plugin m_plugin{};
    const clap_host* m_host = nullptr;
    const clap_host_state* m_hostState = nullptr;
    const clap_host_latency* m_hostLatency = nullptr;
    const clap_host_gui* m_hostGui = nullptr;

    // the hosted plugin: owned and changed by the main thread; m_live is what the audio thread
    // plays, under m_audioMutex
    std::unique_ptr<host::HostedPlugin> m_hosted;
    std::mutex m_audioMutex;
    host::HostedPlugin* m_live = nullptr;
    bool m_liveStarted = false; ///< StartProcessing ran on m_live (under m_audioMutex)

    ChameleonState m_missing; ///< a project's plugin that is not loaded: kept as it was for saving
    std::string m_missingReason;
    PresetInfo m_preset;
    std::string m_status;
    bool m_statusError = false;

    bool m_active = false;
    double m_sampleRate = 48000.0;
    uint32_t m_minFrames = 1, m_maxFrames = 4096;
    uint32_t m_reportedLatency = 0;
    std::vector<host::MidiEvent> m_events; ///< audio thread
    int64_t m_samplePos = 0;               ///< audio thread
    std::vector<float> m_scratch;          ///< the right channel for a mono output

    std::atomic<bool> m_dirtyFromHosted{false};
    std::atomic<bool> m_restartFromHosted{false};

    std::unique_ptr<CloudSession> m_cloud;
    int m_idleTimer = 0;

    // gui
    std::unique_ptr<EditorWindow> m_editor;
    double m_guiScale = 1.0;
    View m_view = View::Browse;
    uint32_t m_guiWidth = 0, m_guiHeight = 0;       ///< the window now, physical pixels; 0 = default
    uint32_t m_hostedWidth = 0, m_hostedHeight = 0; ///< the hosted editor's size
    bool m_hostedResizable = false;
};

} // namespace scc
