#pragma once
// SampleCloud Chameleon: a CLAP instrument that hosts another plugin (CLAP or VST3) and applies
// sample.cloud presets to it.
//
// Threads (CLAP terms): main thread = host UI thread (gui, state, activate, loading plugins);
// audio thread = process(). The hosted plugin is swapped on the main thread under m_audioMutex,
// which the audio thread only try-locks: it never waits, it outputs silence for that block.
//
// Parameters: a host learns a plugin's parameter list once (VST3 fixes it at load), but the hosted
// synth changes. So Chameleon shows a fixed set of kSlots parameters, "slots", and maps each to a
// parameter of the hosted synth: the synth's first kDefaultSlots parameters when it is loaded, the
// rest as knobs of the synth's editor are touched. Only the names follow the synth (CLAP rescan
// INFO, VST3 kParamTitlesChanged). The mapping is saved with the project, so automation keeps
// reaching the same synth parameter.

#include "audition.h"
#include "chameleon_state.h"
#include "clap_host_requests.h"
#include "host/hosted_plugin.h"
#include "pattern_player.h"

#include <clap/clap.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace scc
{

class CloudSession;
class EditorWindow;
class McpHub;
class PreviewJob;
struct PluginProduct;
struct PresetUpload;
struct UploadRender;
struct UploadFormFill;

class ChameleonPlugin
{
public:
    static constexpr uint32_t kSlots = 256;        ///< parameters Chameleon shows its host
    static constexpr uint32_t kDefaultSlots = 128; ///< filled with the synth's first parameters on load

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
    /// Names the current sound: Chameleon's preset title (saved with the project, the upload form's
    /// title) and, where the synth keeps a name in its state that can be edited (patch_info.h), the
    /// synth's own. inSynth: the synth took it. False and error if no synth is loaded or the name is empty.
    bool RenamePreset(const std::string& name, bool& inSynth, std::string& error);
    /// The name RenamePreset gave the current sound, while it is still the preset's title.
    bool PresetRenamed() const { return !m_renamedTo.empty() && m_renamedTo == m_preset.title; }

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

    /// How many slots stand for a synth parameter now (for the editor).
    uint32_t MappedSlots() const;

    /// Uploads the hosted synth's current sound to the user's sample.cloud profile: saves it as a
    /// preset file, renders it with another instance (RendersToMake: the preview first, its phrase
    /// and root from the category, then what else the server asks for), then hands it all with the
    /// form to CloudSession::UploadPreset. False and error when the preset cannot be saved or the
    /// preview cannot start. previewBytes: the most a render may have (0: no limit).
    bool StartUpload(PresetUpload form, const std::vector<UploadRender>& renders, int64_t previewBytes, std::string& error);
    /// Plays what an upload would render as the preview (RendersToMake's first) with the current sound,
    /// into the synth of this instance. False when the DAW has not started the plugin.
    bool Listen(const UploadRender& preview);
    void StopListening();
    bool Listening() const { return m_audition.Playing(); }
    /// Seconds played: 0 for as long as the DAW does not run the plugin.
    double ListenPosition() const { return m_audition.Position(); }
    /// The pattern picked on the Patterns page, how it plays and the page's filters: saved with the
    /// project, without marking it changed (as the Presets page's filters).
    const PatternState& Patterns() const { return m_pattern; }
    void SetPatternFilters(PatternFilters f) { m_pattern.filters = std::move(f); }
    /// Picks a pattern; one that plays gives way to it.
    void SetPattern(std::shared_ptr<const Pattern> p);
    /// The tempo, key and roll, also of the pattern that plays.
    void SetPatternSettings(const PatternSettings& s);
    /// Loops the picked pattern through the synth until StopPattern, whatever preset or synth comes
    /// meanwhile. False when there is no pattern or the DAW has not started the plugin.
    bool PlayPattern();
    void StopPattern();
    bool PatternPlaying() const { return m_patterns.Playing(); }
    bool PatternHeard() const { return m_patterns.Heard(); }
    double PatternPosition() const { return m_patterns.Position(); }
    /// The DAW's tempo; 0: it gives none (the app has no transport).
    double DawTempo() const { return m_dawTempo; }
    /// The tempo the picked pattern plays at and is dragged out with.
    double PatternTempo() const;
    /// What the upload form starts with for the current sound.
    struct UploadDefaults
    {
        std::string title;       ///< the synth's patch name, or the preset's title when the synth has none or set_preset_name renamed it
        bool titleFromSynth = false;
        std::string description; ///< the patch's comment
        std::string patchAuthor; ///< who the synth names as the patch's author
        std::vector<std::string> categoryHints; ///< the synth's own category, the preset file's folder (CategoryFromHints)
    };
    UploadDefaults CurrentUploadDefaults();
    /// What an assistant wrote into the upload form over MCP (UploadFormFill): the editor shows it on
    /// its Upload page, now or when it opens.
    void FillUploadForm(const UploadFormFill& fill);
    /// The fill waiting for the editor, once; null if none.
    std::unique_ptr<UploadFormFill> TakeUploadFormFill();
    /// What the upload form is for: the synth and the patch's defaults. A draft for another key is not
    /// shown: the form starts again for a new sound.
    std::string UploadKey(const UploadDefaults& d) const;
    /// The Presets page's filters as last left, saved with the project (main thread). They do not mark
    /// it changed: looking through presets is no edit.
    const BrowserFilters& GetBrowserFilters() const { return m_browser; }
    void SetBrowserFilters(BrowserFilters f) { m_browser = std::move(f); }
    /// The upload form as last left, saved with the project (UploadDraft).
    UploadDraft GetUploadDraft() const;
    /// Keeps the form's draft. The project is marked changed by an edit of the draft for the same sound,
    /// or when changed says so (an assistant's fill); not by a form that just opened.
    void SetUploadDraft(const UploadDraft& draft, bool changed = false);
    /// Counts drafts that came from a project (StateLoad): the editor takes one up when it changes.
    uint64_t UploadDraftLoads() const { return m_uploadDraftLoads; }
    /// The preview is being rendered (before CloudSession takes over).
    bool UploadPreparing() const;
    /// The upload being prepared replaces the sound of a preset that is there.
    bool UploadPreparingUpdate() const;
    /// Why the last StartUpload stopped before CloudSession took it (empty: it did not).
    const std::string& UploadPrepareError() const { return m_uploadPrepareError; }
    void CancelUpload();

    /// The output's peak per channel (linear) since the last call, and whether a sample went over
    /// full scale (abs > 1). Resets both. For the editor's level meter; any thread.
    struct OutputPeaks { float peak[2]; bool clipped; };
    OutputPeaks TakeOutputPeaks();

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

    // params: the slots
    bool ParamsGetInfo(uint32_t index, clap_param_info* info);
    bool ParamsGetValue(clap_id id, double* value);
    bool ParamsValueToText(clap_id id, double value, char* out, uint32_t size);
    bool ParamsTextToValue(clap_id id, const char* text, double* value);
    void ParamsFlush(const clap_input_events* in, const clap_output_events* out);

    struct Slot
    {
        bool mapped = false;
        uint32_t id = 0; ///< the synth's parameter
        double min = 0.0, max = 1.0;
        uint32_t steps = 0; ///< values from the host are rounded to these; 0: passed on as they are
    };
    static double ToSlot(const Slot& s, double plain);
    static double FromSlot(const Slot& s, double normalized);
    /// Maps the slots to the hosted plugin's parameters: as saved (slot -> parameter id, -1 for
    /// none), else its first kDefaultSlots. Main thread.
    void MapParams(const std::vector<int64_t>* saved);
    std::vector<int64_t> SlotMap() const;
    /// A synth parameter touched in its editor with no slot: it gets the first free one.
    void AssignTouched(uint32_t id);
    /// Gives slots to the knobs touched in the synth's editor, not to the ones the synth reports itself.
    void TakeTouched();
    void Rescan(clap_param_rescan_flags flags);
    /// Slot values from the host's events into m_paramChanges (audio thread or flush).
    void CollectParamChanges(const clap_input_events* in, uint32_t frames);
    /// The synth's own edits back to the host as slot events (audio thread or flush).
    void EmitEdits(const host::EditSink& edits, const clap_output_events* out);
    /// Audio thread: raises m_outPeak and m_outClipped from the block the synth wrote.
    void MeasurePeaks(float* const* out, int channels, uint32_t frames);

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

    /// The MCP server's parameter values into the block (audio thread, or a flush): first in it,
    /// and the host hears of the ones on a slot.
    void TakeMcpChanges(host::EditSink& edits);

    static ChameleonPlugin* From(const clap_plugin* p) { return static_cast<ChameleonPlugin*>(p->plugin_data); }
    friend struct ChameleonCallbacks;
    friend class McpHub;

    clap_plugin m_plugin{};
    const clap_host* m_host = nullptr;
    clap_host_requests::HostRequests m_hostRequests; ///< every request to the host but the gui's
    const clap_host_gui* m_hostGui = nullptr;

    // the hosted plugin: owned and changed by the main thread; m_live is what the audio thread
    // plays, under m_audioMutex
    std::unique_ptr<host::HostedPlugin> m_hosted;
    std::mutex m_audioMutex;
    host::HostedPlugin* m_live = nullptr;
    bool m_liveStarted = false; ///< StartProcessing ran on m_live (under m_audioMutex)

    // A synth loaded for a preset stays silent until the preset is in it: otherwise its start sound is
    // heard in between. It runs meanwhile, since some synths take a state in process(), without new notes.
    enum Quiet : int
    {
        kPlays,
        kSilent,
        kSettles ///< the preset is in: silent until m_quietUntil
    };
    static constexpr std::chrono::milliseconds kSettleTime{100};
    std::atomic<int> m_quiet{kPlays};
    /// By the clock, not by the frames played: a DAW that was stopped meanwhile plays its first note.
    std::atomic<std::chrono::steady_clock::time_point> m_quietUntil{};
    bool m_quietSwaps = false; ///< main thread: Swap puts the next synth in silent
    void TestSwitch();
    /// While it lives a synth that is swapped in stays silent; the end lets it play, whatever happened.
    struct QuietSwaps
    {
        ChameleonPlugin& p;
        explicit QuietSwaps(ChameleonPlugin& plugin) : p(plugin) { p.m_quietSwaps = true; }
        ~QuietSwaps();
        QuietSwaps(const QuietSwaps&) = delete;
        QuietSwaps& operator=(const QuietSwaps&) = delete;
    };

    ChameleonState m_missing; ///< a project's plugin that is not loaded: kept as it was for saving
    std::string m_missingReason;
    PresetInfo m_preset;
    std::string m_renamedTo;
    std::string m_status;
    bool m_statusError = false;
    const host::HostedPlugin* m_crashShown = nullptr; ///< the crashed plugin whose report is in m_status

    bool m_active = false;
    double m_sampleRate = 48000.0;
    uint32_t m_minFrames = 1, m_maxFrames = 4096;
    uint32_t m_reportedLatency = 0;
    std::vector<host::MidiEvent> m_events; ///< audio thread
    int64_t m_samplePos = 0;               ///< audio thread
    Audition m_audition;                   ///< Listen; under m_audioMutex
    PatternPlayer m_patterns;              ///< PlayPattern; under m_audioMutex
    std::atomic<double> m_dawTempo{0.0};   ///< audio thread
    PatternState m_pattern;                ///< main thread
    std::vector<float> m_scratch;          ///< the right channel for a mono output
    std::atomic<float> m_outPeak[2]{};     ///< audio thread raises, TakeOutputPeaks resets
    std::atomic<bool> m_outClipped{false};

    // slots: m_slots is written on the main thread under m_audioMutex and read under it
    std::array<Slot, kSlots> m_slots{};
    std::vector<host::ParamInfo> m_params;             ///< main thread: the hosted plugin's parameters
    std::unordered_map<uint32_t, size_t> m_paramIndex; ///< main thread: id -> m_params index
    std::vector<host::ParamChange> m_paramChanges;     ///< audio thread
    std::vector<host::ParamEdit> m_editStore;          ///< audio thread
    host::SpscQueue<uint32_t, 256> m_touched;          ///< audio -> main: unmapped parameters touched
    std::atomic<uint32_t> m_lastTouched{UINT32_MAX};   ///< set by the audio thread; main: again none
    std::chrono::steady_clock::time_point m_touchesSince{}; ///< main thread: when m_touches began to count
    size_t m_touches = 0;
    /// A touched parameter that just got a slot, with the synth's value then (plain).
    struct Assigned
    {
        uint32_t slot = 0;
        double value = 0.0;
    };
    host::SpscQueue<Assigned, 64> m_assigned;          ///< main -> audio: the host hears of these touches
    std::array<uint32_t, 16> m_openGestures{};         ///< audio thread: unmapped parameters mid-gesture
    uint32_t m_openCount = 0;                          ///< audio thread
    std::atomic<int> m_hostedParamsChanged{0};         ///< 1: values, 2: the list or names

    std::atomic<bool> m_dirtyFromHosted{false};
    std::atomic<bool> m_restartFromHosted{false};

    std::unique_ptr<CloudSession> m_cloud;
    int m_idleTimer = 0;

    // preset upload: the preview being rendered, and the upload waiting for it
    std::unique_ptr<PreviewJob> m_previewJob;
    int64_t m_pendingPreviewBytes = 0; ///< the upload-config's preview_bytes for m_pendingUpload
    std::unique_ptr<PresetUpload> m_pendingUpload;
    std::string m_uploadPrepareError;
    /// Main thread: an upload that went through, or a preset deleted, may be about the sound loaded here.
    void FollowPreset(bool deleted, const std::string& assetId, const std::string& title, int revision);
    std::array<std::string, 4> m_uploadFrom; ///< synth id, then asset id, title and path of the preset, when the upload began
    std::unique_ptr<UploadFormFill> m_uploadFill;
    BrowserFilters m_browser;
    mutable std::mutex m_uploadDraftMutex;
    UploadDraft m_uploadDraft;
    std::atomic<uint64_t> m_uploadDraftLoads{0};

    // gui
    std::unique_ptr<EditorWindow> m_editor;
    double m_guiScale = 1.0;
    View m_view = View::Browse;
    uint32_t m_guiWidth = 0, m_guiHeight = 0;       ///< the window now, physical pixels; 0 = default
    uint32_t m_hostedWidth = 0, m_hostedHeight = 0; ///< the hosted editor's size
    bool m_hostedResizable = false;

    // the MCP server (mcp/mcp_hub.h)
    uint32_t m_mcpId = 0;                                  ///< this instance's number for MCP clients
    host::SpscQueue<host::ParamChange, 512> m_mcpChanges; ///< main -> audio: values the model set
    uint64_t m_mcpPushed = 0;                              ///< main thread: values put in m_mcpChanges
    std::atomic<uint64_t> m_mcpApplied{0};                 ///< audio thread: values taken from it
};

} // namespace scc
