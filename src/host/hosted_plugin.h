#pragma once
// HostedPlugin: one third-party plugin (CLAP or VST3) running inside SampleCloud Chameleon.
//
// Threads: everything except the "audio thread" section runs on the main (UI) thread. The audio
// thread section runs on whatever thread calls it, one call at a time, never at the same time as
// Activate / Deactivate.

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace scc::host
{

enum class Format
{
    Clap,
    Vst3,
};

const char* FormatName(Format f); ///< "clap", "vst3"
bool ParseFormat(const std::string& s, Format& out);

/// One plugin class in a module file, as the scanner found it.
struct PluginDesc
{
    Format format = Format::Clap;
    std::string path;    ///< the module: .clap file, .vst3 bundle folder or file (UTF-8)
    std::string id;      ///< CLAP plugin id, or the VST3 class id as 32 uppercase hex digits
    std::string name;
    std::string vendor;
    std::string version;
    std::string url;
    bool instrument = false; ///< a synth / sampler (CLAP "instrument", VST3 "Instrument" subcategory)
    std::vector<std::string> features; ///< CLAP features or VST3 subcategories, as the plugin says
};

/// A MIDI 1.0 message for the plugin, at a frame of the block.
struct MidiEvent
{
    uint32_t time = 0;
    uint8_t data[3] = {0, 0, 0};
};

/// One automatable parameter of a plugin. Values are the plugin's plain values (VST3: normalized).
struct ParamInfo
{
    uint32_t id = 0; ///< CLAP param id, or VST3 ParamID
    std::string name;
    double min = 0.0, max = 1.0, def = 0.0;
    uint32_t steps = 0; ///< 0: continuous; else how many steps lie between min and max
    bool whole = false; ///< takes only its step values (CLAP stepped): what the host sends is rounded to them
};

/// A parameter value for the plugin at a frame of the block.
struct ParamChange
{
    uint32_t time = 0;
    uint32_t id = 0;
    double value = 0.0;
};

/// What the plugin did to one of its parameters by itself: a knob in its editor, its own modulation
/// of a parameter it reports. Begin / End bracket a gesture (the mouse down on a knob).
struct ParamEdit
{
    enum Kind : uint8_t
    {
        Begin,
        Value,
        End,
    };
    Kind kind = Value;
    uint32_t id = 0;
    double value = 0.0;
};

/// Where Process and FlushParams put the plugin's edits: fixed room, never allocates.
struct EditSink
{
    ParamEdit* data = nullptr;
    uint32_t capacity = 0;
    uint32_t count = 0;
    void Push(const ParamEdit& e)
    {
        if (count < capacity) data[count++] = e;
    }
};

/// Single producer, single consumer queue of fixed size: hands values between the main thread and
/// the audio thread without locks. Push drops the value when full.
template <class T, size_t N>
class SpscQueue
{
public:
    bool Push(const T& v)
    {
        const size_t w = m_write.load(std::memory_order_relaxed);
        const size_t next = (w + 1) % N;
        if (next == m_read.load(std::memory_order_acquire)) return false;
        m_items[w] = v;
        m_write.store(next, std::memory_order_release);
        return true;
    }
    bool Pop(T& out)
    {
        const size_t r = m_read.load(std::memory_order_relaxed);
        if (r == m_write.load(std::memory_order_acquire)) return false;
        out = m_items[r];
        m_read.store((r + 1) % N, std::memory_order_release);
        return true;
    }
    bool Empty() const { return m_read.load(std::memory_order_acquire) == m_write.load(std::memory_order_acquire); }

private:
    T m_items[N]{};
    std::atomic<size_t> m_write{0}, m_read{0};
};

/// The host's transport for one block.
struct Transport
{
    bool valid = false;
    bool playing = false;
    bool recording = false;
    double tempo = 120.0;
    double songPosBeats = 0.0; ///< quarter notes from the start
    double barStartBeats = 0.0;
    int32_t timeSigNum = 4, timeSigDenom = 4;
    bool looping = false;
    double loopStartBeats = 0.0, loopEndBeats = 0.0;
    double loopStartSeconds = 0.0, loopEndSeconds = 0.0;
    int32_t barNumber = 0; ///< the bar at barStartBeats, the first is 0
    int64_t samplePos = 0;
    double songPosSeconds = 0.0; ///< the same place as songPosBeats and samplePos

    double BeatsPerBar() const { return timeSigNum > 0 && timeSigDenom > 0 ? timeSigNum * 4.0 / timeSigDenom : 4.0; }
    /// The bar from songPosBeats, for a host that does not say (one time signature all along).
    void FindBar()
    {
        barNumber = int32_t(std::floor(songPosBeats / BeatsPerBar() + 1e-9));
        barStartBeats = barNumber * BeatsPerBar();
    }
};

/// The transport of an offline render: playing from the start at one tempo, 4/4.
inline Transport PlayingAt(int64_t samplePos, double sampleRate, double tempo = 120.0)
{
    Transport t;
    t.valid = t.playing = true;
    t.tempo = tempo;
    t.samplePos = samplePos;
    t.songPosSeconds = double(samplePos) / sampleRate;
    t.songPosBeats = t.songPosSeconds * tempo / 60.0;
    t.FindBar();
    return t;
}

struct ProcessBlock
{
    uint32_t frames = 0;
    float* out[2] = {nullptr, nullptr}; ///< stereo output, filled (or zeroed) by Process
    const MidiEvent* events = nullptr;  ///< sorted by time
    uint32_t eventCount = 0;
    const ParamChange* params = nullptr; ///< sorted by time
    uint32_t paramCount = 0;
    EditSink* edits = nullptr; ///< the plugin's own edits during this block (may be null)
    Transport transport;
};

class HostedPlugin
{
public:
    virtual ~HostedPlugin() = default;

    const PluginDesc& Desc() const { return m_desc; }
    /// The plugin crashed (or threw) inside a call and Chameleon stopped it: no more calls reach it,
    /// it plays silence and is never destroyed. Only a plugin from LoadPlugin is guarded (Windows).
    virtual bool Crashed() const { return false; }
    /// What crashed, for the user. Any thread.
    virtual std::string CrashReport() const { return {}; }

    // ---- main thread ----
    virtual bool Activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) = 0;
    virtual void Deactivate() = 0;
    virtual bool IsActive() const = 0;
    /// Latency in samples (valid while active).
    virtual uint32_t Latency() = 0;

    /// The plugin's whole state, opaque bytes in a layout of this host (per format).
    virtual bool SaveState(std::vector<uint8_t>& out) = 0;
    virtual bool LoadState(const std::vector<uint8_t>& data) = 0;
    /// The synth's own state, without the layers its format puts around it (state_layers.h): for a JUCE
    /// synth the same bytes in its CLAP and VST3 builds. Load puts this build's layers back on.
    virtual bool SaveOwnState(std::vector<uint8_t>& out) = 0;
    virtual bool LoadOwnState(const std::vector<uint8_t>& data) = 0;
    /// The plugin's current sound as a preset file another host can apply: a .vstpreset for VST3,
    /// the plugin's own saved state (.clap-preset) for CLAP. extension: with the dot.
    virtual bool SavePreset(std::vector<uint8_t>& out, std::string& extension) = 0;

    /// Applies a preset file the way this plugin takes it (preset-load, a VST2 chunk, a .vstpreset).
    /// error: a short reason for the user when it fails.
    virtual bool LoadPresetFile(const std::string& utf8Path, std::string& error) = 0;
    /// How the last preset got in: "preset-load", "state" or "vstpreset" (diagnostics).
    const std::string& PresetRoute() const { return m_presetRoute; }
    /// What the next state or preset is, for the title of a message box the plugin shows about it
    /// (dialog_label.h). Used once; without it a preset goes by its file name.
    void NameNext(std::string what) { m_nextName = std::move(what); }
    /// What a message box of the plugin said during the last state or preset load; empty: none.
    const std::string& LoadMessage() const { return m_loadMessage; }
    /// When the last state or preset load ended (long ago: none yet). Main thread.
    std::chrono::steady_clock::time_point LastLoad() const { return m_lastLoad; }

    /// Main-thread work the plugin asked for (callbacks, timers). Call often (every ~16 ms).
    virtual void Idle() = 0;

    // ---- parameters ----
    /// The parameters a host may automate (not hidden, not read-only), in the plugin's order. Main thread.
    virtual std::vector<ParamInfo> Params() = 0;
    /// The current value of a parameter. Main thread.
    virtual bool GetParamValue(uint32_t id, double& value) = 0;
    virtual bool ParamToText(uint32_t id, double value, std::string& out) = 0;
    virtual bool ParamFromText(uint32_t id, const std::string& text, double& value) = 0;
    /// Parameter changes and the plugin's edits while it is not processing. On the main thread when
    /// the plugin is not active, else on the audio thread, never during Process (CLAP params.flush).
    virtual void FlushParams(const ParamChange* changes, uint32_t count, EditSink& edits) = 0;
    /// The plugin has edits waiting for FlushParams or the next Process. Any thread.
    virtual bool WantsFlush() = 0;
    /// The plugin's parameters changed: true when the list or the names did, false for values only.
    /// Any thread.
    std::function<void(bool listChanged)> onParamsChanged;

    // ---- editor (main thread) ----
    virtual bool HasEditor() = 0;
    /// Opens the plugin's editor as a child of parent (HWND on Windows, NSView* on macOS); width /
    /// height: its size in physical pixels on Windows, in points on macOS.
    virtual bool OpenEditor(void* parent, uint32_t& width, uint32_t& height) = 0;
    virtual void CloseEditor() = 0;
    virtual bool EditorOpen() const = 0;
    /// The parent got a new size; the plugin may adjust it (both in/out). False if it cannot resize.
    virtual bool ResizeEditor(uint32_t& width, uint32_t& height) = 0;
    virtual bool EditorResizable() = 0;

    /// The plugin wants its editor to have a new size (physical pixels). Main thread.
    std::function<void(uint32_t, uint32_t)> onEditorResize;
    /// The plugin changed something that is saved with its state (a knob in its editor). Any thread.
    std::function<void()> onStateDirty;
    /// The plugin needs a restart (latency or ports changed): deactivate and activate again. Any thread.
    std::function<void()> onRestartRequested;

    // ---- audio thread ----
    virtual void StartProcessing() = 0;
    virtual void StopProcessing() = 0;
    virtual void Process(const ProcessBlock& block) = 0;

protected:
    PluginDesc m_desc;
    std::string m_presetRoute;
    std::string m_nextName, m_loadMessage;
    std::chrono::steady_clock::time_point m_lastLoad{};
};

/// Loads and instantiates a plugin (not active yet). nullptr and error on failure. The plugin is
/// guarded: a crash or an exception in it is caught and stops the plugin, not the DAW (Crashed).
std::unique_ptr<HostedPlugin> LoadPlugin(const PluginDesc& desc, std::string& error);
/// load(desc, error) with a crash in it caught, the plugin it made behind the guard (guarded_plugin.cpp).
std::unique_ptr<HostedPlugin> LoadGuarded(const PluginDesc& desc, std::string& error,
                                          std::unique_ptr<HostedPlugin> (*load)(const PluginDesc&, std::string&));

/// Lists the plugin classes in a module file. Used by the out-of-process scanner: a module that
/// crashes takes only the scanner down.
std::vector<PluginDesc> DescribeModule(Format format, const std::string& utf8Path, std::string& error);

// CLAP and VST3 implementations (clap_hosted.cpp, vst3_hosted.cpp).
std::unique_ptr<HostedPlugin> LoadClapPlugin(const PluginDesc& desc, std::string& error);
std::unique_ptr<HostedPlugin> LoadVst3Plugin(const PluginDesc& desc, std::string& error);
std::vector<PluginDesc> DescribeClapModule(const std::string& utf8Path, std::string& error);
std::vector<PluginDesc> DescribeVst3Module(const std::string& utf8Path, std::string& error);

} // namespace scc::host
