// Hosting CLAP plugins.

#include "fxp.h"
#include "hosted_plugin.h"
#include "module_loader.h"
#include "preset_files.h"
#include "state_layers.h"

#include <clap/clap.h>
#include <clap/ext/preset-load.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>
#include <mutex>
#include <thread>

namespace scc::host
{

namespace
{

thread_local bool t_isAudioThread = false;

/// A loaded .clap module. Modules stay loaded (and initialized) until the process ends: unloading
/// plugin code is a classic source of crashes in hosts, and the shell switches between few plugins.
struct ClapModule
{
    const clap_plugin_entry* entry = nullptr;
    const clap_plugin_factory* factory = nullptr;
};

const ClapModule* OpenClapModule(const std::string& path, std::string& error)
{
    static std::mutex mutex;
    static std::map<std::string, ClapModule> modules;
    std::lock_guard<std::mutex> lock(mutex);
    auto it = modules.find(path);
    if (it != modules.end()) return &it->second;

    // a bundle folder: its binary is loaded, and clap_entry.init gets the binary's path too
    const std::string binary = ClapBinaryPath(path);
    void* lib = LoadModule(binary, error);
    if (!lib) return nullptr;
    auto* entry = static_cast<const clap_plugin_entry*>(ModuleSymbol(lib, "clap_entry"));
    if (!entry)
    {
        error = "not a CLAP plugin (no clap_entry)";
        return nullptr;
    }
    if (!clap_version_is_compatible(entry->clap_version))
    {
        error = "unsupported CLAP version";
        return nullptr;
    }
    if (!entry->init(binary.c_str()))
    {
        error = "the plugin's clap_entry.init failed";
        return nullptr;
    }
    ClapModule m;
    m.entry = entry;
    m.factory = static_cast<const clap_plugin_factory*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    if (!m.factory)
    {
        error = "the module has no plugin factory";
        return nullptr;
    }
    return &(modules[path] = m);
}

bool HasFeature(const clap_plugin_descriptor* d, const char* feature)
{
    if (!d->features) return false;
    for (auto f = d->features; *f; ++f)
        if (!std::strcmp(*f, feature)) return true;
    return false;
}

PluginDesc DescFrom(const clap_plugin_descriptor* d, const std::string& path)
{
    PluginDesc p;
    p.format = Format::Clap;
    p.path = path;
    p.id = d->id ? d->id : "";
    p.name = d->name ? d->name : "";
    p.vendor = d->vendor ? d->vendor : "";
    p.version = d->version ? d->version : "";
    p.url = d->url ? d->url : "";
    if (d->features)
        for (auto f = d->features; *f; ++f) p.features.emplace_back(*f);
    p.instrument = HasFeature(d, CLAP_PLUGIN_FEATURE_INSTRUMENT);
    return p;
}

// ---- event lists ----

struct InEvents
{
    std::vector<const clap_event_header*> list;
    clap_input_events api{this, &Size, &Get};
    static uint32_t Size(const clap_input_events* l) { return uint32_t(static_cast<const InEvents*>(l->ctx)->list.size()); }
    static const clap_event_header* Get(const clap_input_events* l, uint32_t i)
    {
        auto* self = static_cast<const InEvents*>(l->ctx);
        return i < self->list.size() ? self->list[i] : nullptr;
    }
};

/// The plugin's output events: its parameter edits go to sink, the rest is dropped.
struct OutEvents
{
    EditSink* sink = nullptr;
    clap_output_events api{this, &Push};
    static bool Push(const clap_output_events* l, const clap_event_header* h)
    {
        auto* self = static_cast<OutEvents*>(l->ctx);
        if (!self->sink || !h || h->space_id != CLAP_CORE_EVENT_SPACE_ID) return true;
        if (h->type == CLAP_EVENT_PARAM_VALUE)
        {
            const auto* e = reinterpret_cast<const clap_event_param_value*>(h);
            self->sink->Push({ParamEdit::Value, e->param_id, e->value});
        }
        else if (h->type == CLAP_EVENT_PARAM_GESTURE_BEGIN || h->type == CLAP_EVENT_PARAM_GESTURE_END)
        {
            const auto* e = reinterpret_cast<const clap_event_param_gesture*>(h);
            self->sink->Push({h->type == CLAP_EVENT_PARAM_GESTURE_BEGIN ? ParamEdit::Begin : ParamEdit::End, e->param_id, 0.0});
        }
        return true;
    }
};

struct VectorOStream
{
    std::vector<uint8_t>* out;
    clap_ostream api{this, &Write};
    static int64_t Write(const clap_ostream* s, const void* buf, uint64_t size)
    {
        auto* self = static_cast<VectorOStream*>(s->ctx);
        const auto* p = static_cast<const uint8_t*>(buf);
        self->out->insert(self->out->end(), p, p + size);
        return int64_t(size);
    }
};

struct VectorIStream
{
    const std::vector<uint8_t>* in;
    size_t pos = 0;
    clap_istream api{this, &Read};
    static int64_t Read(const clap_istream* s, void* buf, uint64_t size)
    {
        auto* self = static_cast<VectorIStream*>(s->ctx);
        const size_t n = size_t(std::min<uint64_t>(size, self->in->size() - self->pos));
        if (n) std::memcpy(buf, self->in->data() + self->pos, n);
        self->pos += n;
        return int64_t(n);
    }
};

class ClapHosted final : public HostedPlugin
{
public:
    explicit ClapHosted(const PluginDesc& desc) : m_mainThread(std::this_thread::get_id())
    {
        m_desc = desc;
        m_host.clap_version = CLAP_VERSION;
        m_host.host_data = this;
        m_host.name = "SampleCloud Chameleon";
        m_host.vendor = "sample.cloud";
        m_host.url = "https://sample.cloud";
        m_host.version = "0.1.0";
        m_host.get_extension = &HostGetExtension;
        m_host.request_restart = [](const clap_host* h) {
            auto* self = Self(h);
            if (self->onRestartRequested) self->onRestartRequested();
        };
        m_host.request_process = [](const clap_host*) {};
        m_host.request_callback = [](const clap_host* h) { Self(h)->m_callbackRequested = true; };
        // room for events before the first activation too (FlushParams while inactive)
        m_eventStore.reserve(4096);
        m_in.list.reserve(4097);
    }

    ~ClapHosted() override
    {
        if (m_plugin)
        {
            CloseEditor();
            Deactivate();
            m_plugin->destroy(m_plugin);
            m_plugin = nullptr;
        }
    }

    bool Create(const clap_plugin_factory* factory, std::string& error)
    {
        m_plugin = factory->create_plugin(factory, &m_host, m_desc.id.c_str());
        if (!m_plugin)
        {
            error = "the factory could not create " + m_desc.id;
            return false;
        }
        if (!m_plugin->init(m_plugin))
        {
            error = "the plugin's init failed";
            m_plugin->destroy(m_plugin);
            m_plugin = nullptr;
            return false;
        }
        m_extAudioPorts = Ext<clap_plugin_audio_ports>(CLAP_EXT_AUDIO_PORTS);
        m_extNotePorts = Ext<clap_plugin_note_ports>(CLAP_EXT_NOTE_PORTS);
        m_extState = Ext<clap_plugin_state>(CLAP_EXT_STATE);
        m_extGui = Ext<clap_plugin_gui>(CLAP_EXT_GUI);
        m_extLatency = Ext<clap_plugin_latency>(CLAP_EXT_LATENCY);
        m_extTimer = Ext<clap_plugin_timer_support>(CLAP_EXT_TIMER_SUPPORT);
        m_extParams = Ext<clap_plugin_params>(CLAP_EXT_PARAMS);
        m_extPresetLoad = Ext<clap_plugin_preset_load>(CLAP_EXT_PRESET_LOAD);
        if (!m_extPresetLoad) m_extPresetLoad = Ext<clap_plugin_preset_load>(CLAP_EXT_PRESET_LOAD_COMPAT);
        return true;
    }

    // ---- main thread ----

    bool Activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override
    {
        if (m_active) return true;
        ReadPorts();
        m_maxFrames = std::max<uint32_t>(maxFrames, 1);
        AllocateBuffers();
        if (!m_plugin->activate(m_plugin, sampleRate, std::max<uint32_t>(minFrames, 1), m_maxFrames)) return false;
        // the cookies the audio thread passes back with parameter events: the list cannot change
        // while the plugin is active
        m_cookies.clear();
        if (m_extParams)
            for (const auto& [id, cookie] : ParamCookies()) m_cookies[id] = cookie;
        m_active = true;
        return true;
    }

    void Deactivate() override
    {
        if (!m_active) return;
        m_plugin->deactivate(m_plugin);
        m_active = false;
    }

    bool IsActive() const override { return m_active; }

    uint32_t Latency() override { return (m_active && m_extLatency) ? m_extLatency->get(m_plugin) : 0; }

    bool SaveState(std::vector<uint8_t>& out) override
    {
        out.clear();
        if (!m_extState) return false;
        VectorOStream s{&out};
        return m_extState->save(m_plugin, &s.api);
    }

    bool LoadState(const std::vector<uint8_t>& data) override
    {
        if (!m_extState) return false;
        VectorIStream s{&data};
        return m_extState->load(m_plugin, &s.api);
    }

    bool SaveOwnState(std::vector<uint8_t>& out) override
    {
        if (!SaveState(out)) return false;
        out = SplitState(out).core;
        return true;
    }

    bool LoadOwnState(const std::vector<uint8_t>& data) override { return LoadState(data); }

    bool SavePreset(std::vector<uint8_t>& out, std::string& extension) override
    {
        // CLAP has no preset file of its own: a .clap-preset is the state as the plugin saved it
        extension = ".clap-preset";
        return SaveState(out) && !out.empty();
    }

    bool LoadPresetFile(const std::string& path, std::string& error) override
    {
        m_presetError.clear();
        // a saved state (also the one in a .vstpreset) is only for the plugin's state, not for its own preset loader
        const PresetKind kind = PresetKindOf(path);
        if (kind != PresetKind::ClapState && kind != PresetKind::VstPreset && kind != PresetKind::Dx7Cartridge && m_extPresetLoad && m_extPresetLoad->from_location(m_plugin, CLAP_PRESET_DISCOVERY_LOCATION_FILE, path.c_str(), nullptr))
        {
            m_presetRoute = "preset-load";
            error = m_presetError;
            return m_presetError.empty();
        }
        m_presetRoute = "state";
        std::vector<uint8_t> bytes, state;
        if (!ReadFile(path, bytes))
        {
            error = "cannot read the preset file";
            return false;
        }
        if (!PresetToState(kind, bytes, state, error)) return false;
        if (LoadState(state)) return true;
        error = m_presetError.empty() ? "the plugin did not accept the preset" : m_presetError;
        return false;
    }

    void Idle() override
    {
        if (m_callbackRequested.exchange(false)) m_plugin->on_main_thread(m_plugin);
        if (m_extTimer && !m_timers.empty())
        {
            const auto now = std::chrono::steady_clock::now();
            for (auto& [id, t] : m_timers)
                if (now - t.last >= t.period)
                {
                    t.last = now;
                    m_extTimer->on_timer(m_plugin, id);
                }
        }
    }

    // ---- parameters ----

    std::vector<ParamInfo> Params() override
    {
        std::vector<ParamInfo> out;
        if (!m_extParams) return out;
        const uint32_t n = m_extParams->count(m_plugin);
        for (uint32_t i = 0; i < n; ++i)
        {
            clap_param_info info{};
            if (!m_extParams->get_info(m_plugin, i, &info)) continue;
            if (!(info.flags & CLAP_PARAM_IS_AUTOMATABLE) || (info.flags & (CLAP_PARAM_IS_HIDDEN | CLAP_PARAM_IS_READONLY))) continue;
            ParamInfo p;
            p.id = info.id;
            p.name = info.name;
            p.min = info.min_value;
            p.max = info.max_value;
            p.def = info.default_value;
            if (info.flags & CLAP_PARAM_IS_STEPPED) p.steps = uint32_t(std::max(0.0, std::round(info.max_value - info.min_value)));
            if (p.steps == 1 && HasMiddleValue(info)) p.steps = 0;
            p.whole = p.steps > 0;
            out.push_back(std::move(p));
        }
        return out;
    }

    /// A stepped 0..1 parameter whose middle reads as a value of its own: steps it keeps in 0..1
    /// (JUCE's CLAP builds mark a choice of many this way), not a switch. Snapped to two steps,
    /// every value the host sends back would land on the first or the last choice.
    bool HasMiddleValue(const clap_param_info& info)
    {
        char low[256] = {}, middle[256] = {}, high[256] = {};
        if (!m_extParams->value_to_text(m_plugin, info.id, info.min_value, low, sizeof(low)) ||
            !m_extParams->value_to_text(m_plugin, info.id, (info.min_value + info.max_value) / 2, middle, sizeof(middle)) ||
            !m_extParams->value_to_text(m_plugin, info.id, info.max_value, high, sizeof(high)))
            return false;
        return std::strcmp(middle, low) != 0 && std::strcmp(middle, high) != 0;
    }

    bool GetParamValue(uint32_t id, double& value) override { return m_extParams && m_extParams->get_value(m_plugin, id, &value); }

    bool ParamToText(uint32_t id, double value, std::string& out) override
    {
        char buf[256] = {};
        if (!m_extParams || !m_extParams->value_to_text(m_plugin, id, value, buf, sizeof(buf))) return false;
        out = buf;
        return true;
    }

    bool ParamFromText(uint32_t id, const std::string& text, double& value) override
    {
        return m_extParams && m_extParams->text_to_value(m_plugin, id, text.c_str(), &value);
    }

    void FlushParams(const ParamChange* changes, uint32_t count, EditSink& edits) override
    {
        m_flushRequested = false;
        if (!m_extParams) return;
        m_eventStore.clear();
        m_in.list.clear();
        for (uint32_t i = 0; i < count && m_eventStore.size() < m_eventStore.capacity(); ++i)
        {
            m_eventStore.push_back(ParamEvent(changes[i], 0));
            m_in.list.push_back(&m_eventStore.back().header);
        }
        m_out.sink = &edits;
        m_extParams->flush(m_plugin, &m_in.api, &m_out.api);
        m_out.sink = nullptr;
    }

    bool WantsFlush() override { return m_flushRequested; }

    // ---- editor ----

#ifdef _WIN32
    static constexpr const char* kWindowApi = CLAP_WINDOW_API_WIN32;
#elif defined(__APPLE__)
    static constexpr const char* kWindowApi = CLAP_WINDOW_API_COCOA;
#else
    static constexpr const char* kWindowApi = CLAP_WINDOW_API_X11;
#endif

    bool HasEditor() override { return m_extGui && m_extGui->is_api_supported(m_plugin, kWindowApi, false); }

    bool OpenEditor(void* parent, uint32_t& width, uint32_t& height) override
    {
        if (!HasEditor()) return false;
        if (m_guiCreated) CloseEditor();
        if (!m_extGui->create(m_plugin, kWindowApi, false)) return false;
        m_guiCreated = true;
        clap_window w{};
        w.api = kWindowApi;
#ifdef _WIN32
        w.win32 = parent;
#elif defined(__APPLE__)
        w.cocoa = parent;
#else
        w.x11 = clap_xwnd(reinterpret_cast<uintptr_t>(parent));
#endif
        if (!m_extGui->set_parent(m_plugin, &w))
        {
            CloseEditor();
            return false;
        }
        if (!m_extGui->get_size(m_plugin, &width, &height)) width = 800, height = 500;
        m_extGui->show(m_plugin);
        return true;
    }

    void CloseEditor() override
    {
        if (!m_guiCreated) return;
        m_extGui->hide(m_plugin);
        m_extGui->destroy(m_plugin);
        m_guiCreated = false;
    }

    bool EditorOpen() const override { return m_guiCreated; }

    bool EditorResizable() override { return m_guiCreated && m_extGui->can_resize(m_plugin); }

    bool ResizeEditor(uint32_t& width, uint32_t& height) override
    {
        if (!m_guiCreated || !m_extGui->can_resize(m_plugin)) return false;
        m_extGui->adjust_size(m_plugin, &width, &height);
        return m_extGui->set_size(m_plugin, width, height);
    }

    // ---- audio thread ----

    void StartProcessing() override
    {
        t_isAudioThread = true;
        if (!m_processing && m_active) m_processing = m_plugin->start_processing(m_plugin);
    }

    void StopProcessing() override
    {
        t_isAudioThread = true;
        if (m_processing) m_plugin->stop_processing(m_plugin);
        m_processing = false;
    }

    void Process(const ProcessBlock& b) override
    {
        t_isAudioThread = true;
        const uint32_t frames = std::min(b.frames, m_maxFrames);
        if (!m_processing || frames == 0)
        {
            Silence(b);
            return;
        }
        for (auto& port : m_inBuffers)
            for (auto& ch : port) std::fill(ch.begin(), ch.begin() + frames, 0.0f);

        // events: notes as CLAP notes where the plugin takes them, everything else as MIDI
        m_eventStore.clear();
        m_in.list.clear();
        m_transportValid = false;
        if (b.transport.valid) FillTransport(b.transport);
        for (uint32_t i = 0; i < b.eventCount; ++i)
        {
            const MidiEvent& e = b.events[i];
            if (e.time >= frames) continue;
            const uint8_t status = e.data[0] & 0xF0, chan = e.data[0] & 0x0F;
            const bool noteOn = status == 0x90 && e.data[2] > 0;
            const bool noteOff = status == 0x80 || (status == 0x90 && e.data[2] == 0);
            Event ev{};
            if ((noteOn || noteOff) && (m_noteDialects & CLAP_NOTE_DIALECT_CLAP))
            {
                ev.note.header = {sizeof(clap_event_note), e.time, CLAP_CORE_EVENT_SPACE_ID,
                                  uint16_t(noteOn ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF), 0};
                ev.note.note_id = -1;
                ev.note.port_index = int16_t(m_notePort);
                ev.note.channel = int16_t(chan);
                ev.note.key = int16_t(e.data[1]);
                ev.note.velocity = e.data[2] / 127.0;
            }
            else if (m_noteDialects & CLAP_NOTE_DIALECT_MIDI)
            {
                ev.midi.header = {sizeof(clap_event_midi), e.time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};
                ev.midi.port_index = uint16_t(m_notePort);
                std::memcpy(ev.midi.data, e.data, 3);
            }
            else
                continue;
            if (m_eventStore.size() == m_eventStore.capacity()) break; // never allocate here
            m_eventStore.push_back(ev);
        }
        for (uint32_t i = 0; i < b.paramCount && m_eventStore.size() < m_eventStore.capacity(); ++i)
            if (b.params[i].time < frames) m_eventStore.push_back(ParamEvent(b.params[i], b.params[i].time));
        if (m_transportValid) m_in.list.push_back(&m_transport.header);
        for (auto& ev : m_eventStore) m_in.list.push_back(&ev.header);
        // notes and parameter changes arrive as two sorted lists: one list, by time
        std::stable_sort(m_in.list.begin(), m_in.list.end(), [](const clap_event_header* a, const clap_event_header* b) { return a->time < b->time; });
        m_flushRequested = false;

        clap_process p{};
        p.steady_time = m_steadyTime;
        p.frames_count = frames;
        p.transport = m_transportValid ? &m_transport : nullptr;
        p.audio_inputs = m_inPorts.empty() ? nullptr : m_inPorts.data();
        p.audio_inputs_count = uint32_t(m_inPorts.size());
        p.audio_outputs = m_outPorts.empty() ? nullptr : m_outPorts.data();
        p.audio_outputs_count = uint32_t(m_outPorts.size());
        p.in_events = &m_in.api;
        p.out_events = &m_out.api;
        m_out.sink = b.edits;
        const clap_process_status st = m_plugin->process(m_plugin, &p);
        m_out.sink = nullptr;
        m_steadyTime += frames;
        if (st == CLAP_PROCESS_ERROR || m_outPorts.empty())
        {
            Silence(b);
            return;
        }
        // the main output: mono goes to both sides
        const auto& main = m_outPorts[m_mainOut];
        for (int c = 0; c < 2; ++c)
        {
            const float* src = main.data32[std::min<uint32_t>(uint32_t(c), main.channel_count - 1)];
            if (b.out[c]) std::memcpy(b.out[c], src, sizeof(float) * frames);
        }
        for (int c = 0; c < 2; ++c)
            if (b.out[c] && frames < b.frames) std::fill(b.out[c] + frames, b.out[c] + b.frames, 0.0f);
    }

private:
    union Event
    {
        clap_event_header header;
        clap_event_note note;
        clap_event_midi midi;
        clap_event_param_value param;
    };

    Event ParamEvent(const ParamChange& c, uint32_t time) const
    {
        Event ev{};
        ev.param.header = {sizeof(clap_event_param_value), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
        ev.param.param_id = c.id;
        const auto cookie = m_cookies.find(c.id);
        ev.param.cookie = cookie == m_cookies.end() ? nullptr : cookie->second;
        ev.param.note_id = -1;
        ev.param.port_index = -1;
        ev.param.channel = -1;
        ev.param.key = -1;
        ev.param.value = c.value;
        return ev;
    }

    std::vector<std::pair<clap_id, void*>> ParamCookies() const
    {
        std::vector<std::pair<clap_id, void*>> out;
        const uint32_t n = m_extParams->count(m_plugin);
        for (uint32_t i = 0; i < n; ++i)
        {
            clap_param_info info{};
            if (m_extParams->get_info(m_plugin, i, &info)) out.emplace_back(info.id, info.cookie);
        }
        return out;
    }

    struct Timer
    {
        std::chrono::milliseconds period;
        std::chrono::steady_clock::time_point last;
    };

    static ClapHosted* Self(const clap_host* h) { return static_cast<ClapHosted*>(h->host_data); }

    template <class T>
    const T* Ext(const char* id)
    {
        return static_cast<const T*>(m_plugin->get_extension(m_plugin, id));
    }

    static void Silence(const ProcessBlock& b)
    {
        for (int c = 0; c < 2; ++c)
            if (b.out[c]) std::fill(b.out[c], b.out[c] + b.frames, 0.0f);
    }

    void ReadPorts()
    {
        m_inChannels.clear();
        m_outChannels.clear();
        m_mainOut = 0;
        if (m_extAudioPorts)
        {
            for (int dir = 0; dir < 2; ++dir)
            {
                const bool input = dir == 0;
                const uint32_t n = m_extAudioPorts->count(m_plugin, input);
                for (uint32_t i = 0; i < n; ++i)
                {
                    clap_audio_port_info info{};
                    if (!m_extAudioPorts->get(m_plugin, i, input, &info)) continue;
                    (input ? m_inChannels : m_outChannels).push_back(std::max<uint32_t>(info.channel_count, 1));
                    if (!input && (info.flags & CLAP_AUDIO_PORT_IS_MAIN) && m_outChannels.size() > 1 && m_mainOut == 0)
                        m_mainOut = uint32_t(m_outChannels.size() - 1);
                }
            }
        }
        m_noteDialects = 0;
        m_notePort = 0;
        if (m_extNotePorts && m_extNotePorts->count(m_plugin, true) > 0)
        {
            clap_note_port_info info{};
            if (m_extNotePorts->get(m_plugin, 0, true, &info)) m_noteDialects = info.supported_dialects;
        }
    }

    void AllocateBuffers()
    {
        auto alloc = [&](const std::vector<uint32_t>& chans, std::vector<std::vector<std::vector<float>>>& bufs,
                         std::vector<std::vector<float*>>& ptrs, std::vector<clap_audio_buffer>& ports) {
            bufs.assign(chans.size(), {});
            ptrs.assign(chans.size(), {});
            ports.assign(chans.size(), clap_audio_buffer{});
            for (size_t i = 0; i < chans.size(); ++i)
            {
                bufs[i].assign(chans[i], std::vector<float>(m_maxFrames, 0.0f));
                for (auto& ch : bufs[i]) ptrs[i].push_back(ch.data());
                ports[i].data32 = ptrs[i].data();
                ports[i].channel_count = chans[i];
            }
        };
        alloc(m_inChannels, m_inBuffers, m_inPtrs, m_inPorts);
        alloc(m_outChannels, m_outBuffers, m_outPtrs, m_outPorts);
        m_eventStore.clear();
        m_eventStore.reserve(4096);
        m_in.list.reserve(4097);
    }

    void FillTransport(const Transport& t)
    {
        auto beats = [](double b) { return clap_beattime(std::llround(b * double(CLAP_BEATTIME_FACTOR))); };
        auto seconds = [](double s) { return clap_sectime(std::llround(s * double(CLAP_SECTIME_FACTOR))); };
        m_transport = {};
        m_transport.header = {sizeof(clap_event_transport), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT, 0};
        // some arpeggiators and sequencers run only with the seconds timeline too (Mono/Fury)
        m_transport.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_SECONDS_TIMELINE |
                            CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
        if (t.playing) m_transport.flags |= CLAP_TRANSPORT_IS_PLAYING;
        if (t.recording) m_transport.flags |= CLAP_TRANSPORT_IS_RECORDING;
        if (t.looping) m_transport.flags |= CLAP_TRANSPORT_IS_LOOP_ACTIVE;
        m_transport.song_pos_beats = beats(t.songPosBeats);
        m_transport.song_pos_seconds = seconds(t.songPosSeconds);
        m_transport.tempo = t.tempo;
        m_transport.bar_start = beats(t.barStartBeats);
        m_transport.bar_number = t.barNumber;
        m_transport.loop_start_beats = beats(t.loopStartBeats);
        m_transport.loop_end_beats = beats(t.loopEndBeats);
        m_transport.loop_start_seconds = seconds(t.loopStartSeconds);
        m_transport.loop_end_seconds = seconds(t.loopEndSeconds);
        m_transport.tsig_num = uint16_t(t.timeSigNum);
        m_transport.tsig_denom = uint16_t(t.timeSigDenom);
        m_transportValid = true;
    }

    // ---- host extensions ----

    static const void* HostGetExtension(const clap_host* h, const char* id)
    {
        static const clap_host_log log{[](const clap_host*, clap_log_severity, const char* msg) { DebugLog(msg); }};
        static const clap_host_thread_check threadCheck{
            [](const clap_host* host) { return std::this_thread::get_id() == Self(host)->m_mainThread; },
            [](const clap_host*) { return t_isAudioThread; }};
        static const clap_host_audio_ports audioPorts{[](const clap_host*, uint32_t) { return false; },
                                                     [](const clap_host* host, uint32_t) {
                                                         auto* self = Self(host);
                                                         if (self->onRestartRequested) self->onRestartRequested();
                                                     }};
        static const clap_host_note_ports notePorts{
            [](const clap_host*) -> uint32_t { return CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI; },
            [](const clap_host*, uint32_t) {}};
        static const clap_host_params params{[](const clap_host* host, clap_param_rescan_flags flags) {
                                                 auto* self = Self(host);
                                                 if (self->onParamsChanged)
                                                     self->onParamsChanged((flags & (CLAP_PARAM_RESCAN_ALL | CLAP_PARAM_RESCAN_INFO)) != 0);
                                             },
                                             [](const clap_host*, clap_id, clap_param_clear_flags) {},
                                             [](const clap_host* host) { Self(host)->m_flushRequested = true; }};
        static const clap_host_state state{[](const clap_host* host) {
            auto* self = Self(host);
            if (self->onStateDirty) self->onStateDirty();
        }};
        static const clap_host_latency latency{[](const clap_host* host) {
            auto* self = Self(host);
            if (self->onRestartRequested) self->onRestartRequested();
        }};
        static const clap_host_gui gui{
            [](const clap_host*) {},
            [](const clap_host* host, uint32_t w, uint32_t hgt) {
                auto* self = Self(host);
                if (self->onEditorResize) self->onEditorResize(w, hgt);
                return true;
            },
            [](const clap_host*) { return false; }, [](const clap_host*) { return false; },
            [](const clap_host* host, bool) { Self(host)->m_guiCreated = false; }};
        static const clap_host_timer_support timers{
            [](const clap_host* host, uint32_t periodMs, clap_id* timerId) {
                auto* self = Self(host);
                const clap_id id = self->m_nextTimer++;
                self->m_timers[id] = {std::chrono::milliseconds(std::max<uint32_t>(periodMs, 10)), std::chrono::steady_clock::now()};
                *timerId = id;
                return true;
            },
            [](const clap_host* host, clap_id timerId) { return Self(host)->m_timers.erase(timerId) > 0; }};
        static const clap_host_preset_load presetLoad{
            [](const clap_host* host, uint32_t, const char*, const char*, int32_t, const char* msg) {
                Self(host)->m_presetError = msg ? msg : "the plugin could not load the preset";
            },
            [](const clap_host*, uint32_t, const char*, const char*) {}};

        if (!std::strcmp(id, CLAP_EXT_LOG)) return &log;
        if (!std::strcmp(id, CLAP_EXT_THREAD_CHECK)) return &threadCheck;
        if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audioPorts;
        if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS)) return &notePorts;
        if (!std::strcmp(id, CLAP_EXT_PARAMS)) return &params;
        if (!std::strcmp(id, CLAP_EXT_STATE)) return &state;
        if (!std::strcmp(id, CLAP_EXT_LATENCY)) return &latency;
        if (!std::strcmp(id, CLAP_EXT_GUI)) return &gui;
        if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT)) return &timers;
        if (!std::strcmp(id, CLAP_EXT_PRESET_LOAD) || !std::strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT)) return &presetLoad;
        return nullptr;
    }

    clap_host m_host{};
    const clap_plugin* m_plugin = nullptr;
    std::thread::id m_mainThread;

    const clap_plugin_audio_ports* m_extAudioPorts = nullptr;
    const clap_plugin_note_ports* m_extNotePorts = nullptr;
    const clap_plugin_state* m_extState = nullptr;
    const clap_plugin_gui* m_extGui = nullptr;
    const clap_plugin_latency* m_extLatency = nullptr;
    const clap_plugin_timer_support* m_extTimer = nullptr;
    const clap_plugin_params* m_extParams = nullptr;
    const clap_plugin_preset_load* m_extPresetLoad = nullptr;

    bool m_active = false;
    bool m_processing = false;
    bool m_guiCreated = false;
    std::atomic<bool> m_callbackRequested{false};
    std::atomic<bool> m_flushRequested{false};
    std::unordered_map<clap_id, void*> m_cookies; ///< written while inactive, read by the audio thread
    std::map<clap_id, Timer> m_timers;
    clap_id m_nextTimer = 1;
    std::string m_presetError;

    uint32_t m_maxFrames = 0;
    std::vector<uint32_t> m_inChannels, m_outChannels;
    uint32_t m_mainOut = 0;
    uint32_t m_noteDialects = 0;
    uint32_t m_notePort = 0;
    std::vector<std::vector<std::vector<float>>> m_inBuffers, m_outBuffers;
    std::vector<std::vector<float*>> m_inPtrs, m_outPtrs;
    std::vector<clap_audio_buffer> m_inPorts, m_outPorts;
    std::vector<Event> m_eventStore;
    InEvents m_in;
    OutEvents m_out;
    clap_event_transport m_transport{};
    bool m_transportValid = false;
    int64_t m_steadyTime = 0;
};

} // namespace

std::unique_ptr<HostedPlugin> LoadClapPlugin(const PluginDesc& desc, std::string& error)
{
    const ClapModule* m = OpenClapModule(desc.path, error);
    if (!m) return nullptr;
    auto p = std::make_unique<ClapHosted>(desc);
    if (!p->Create(m->factory, error)) return nullptr;
    return p;
}

std::vector<PluginDesc> DescribeClapModule(const std::string& path, std::string& error)
{
    std::vector<PluginDesc> out;
    const ClapModule* m = OpenClapModule(path, error);
    if (!m) return out;
    const uint32_t n = m->factory->get_plugin_count(m->factory);
    for (uint32_t i = 0; i < n; ++i)
        if (const clap_plugin_descriptor* d = m->factory->get_plugin_descriptor(m->factory, i)) out.push_back(DescFrom(d, path));
    return out;
}

} // namespace scc::host
