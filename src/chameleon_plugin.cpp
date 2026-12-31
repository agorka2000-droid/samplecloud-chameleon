#include "chameleon_plugin.h"

#include "cloud_session.h"
#include "editor_platform.h"
#include "editor_window.h"
#include "host/preset_files.h"
#include "mcp/mcp_hub.h"
#include "patch_info.h"
#include "plugin_info.h"
#include "plugin_registry.h"
#include "synth_installer.h"
#include "preview_job.h"
#include "product_match.h"
#include "settings.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <utility>

namespace scc
{

namespace
{
const char* const kFeatures[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_SYNTHESIZER, CLAP_PLUGIN_FEATURE_STEREO, nullptr};

const clap_plugin_descriptor kDescriptor = {
    CLAP_VERSION_INIT,
    SCC_ID,
    SCC_NAME,
    SCC_VENDOR,
    SCC_URL,
    "", // manual_url
    "", // support_url
    SCC_VERSION,
    "Loads the synth a sample.cloud preset is for and applies the preset.",
    kFeatures,
};

constexpr unsigned kIdleMs = 15;
constexpr size_t kMaxEvents = 4096;

int g_instances = 0; // main thread
} // namespace

// =====================================================================================
// C callbacks -> ChameleonPlugin methods
// =====================================================================================

struct ChameleonCallbacks
{
    static bool init(const clap_plugin* p) { return ChameleonPlugin::From(p)->Init(); }
    static void destroy(const clap_plugin* p) { delete ChameleonPlugin::From(p); }
    static bool activate(const clap_plugin* p, double sr, uint32_t minFrames, uint32_t maxFrames)
    {
        return ChameleonPlugin::From(p)->Activate(sr, minFrames, maxFrames);
    }
    static void deactivate(const clap_plugin* p) { ChameleonPlugin::From(p)->Deactivate(); }
    static bool start_processing(const clap_plugin* p) { return ChameleonPlugin::From(p)->StartProcessing(); }
    static void stop_processing(const clap_plugin* p) { ChameleonPlugin::From(p)->StopProcessing(); }
    static void reset(const clap_plugin* p) { ChameleonPlugin::From(p)->Reset(); }
    static clap_process_status process(const clap_plugin* p, const clap_process* pr) { return ChameleonPlugin::From(p)->Process(pr); }
    static const void* get_extension(const clap_plugin* p, const char* id) { return ChameleonPlugin::From(p)->GetExtension(id); }
    static void on_main_thread(const clap_plugin* p) { ChameleonPlugin::From(p)->Idle(); }
    // timer-support: under hosts that must not get request_callback (clap_host_requests.h) a host
    // timer stands in for it
    static void timer_on_timer(const clap_plugin* p, clap_id timerId)
    {
        ChameleonPlugin* self = ChameleonPlugin::From(p);
        bool callback = false;
        if (self->m_hostRequests.OnTimer(timerId, callback) && callback) self->Idle();
    }

    // audio ports: one stereo output
    static uint32_t audio_ports_count(const clap_plugin*, bool isInput) { return isInput ? 0 : 1; }
    static bool audio_ports_get(const clap_plugin*, uint32_t index, bool isInput, clap_audio_port_info* info)
    {
        if (isInput || index != 0) return false;
        info->id = 0;
        std::snprintf(info->name, sizeof(info->name), "%s", "Main Out");
        info->flags = CLAP_AUDIO_PORT_IS_MAIN;
        info->channel_count = 2;
        info->port_type = CLAP_PORT_STEREO;
        info->in_place_pair = CLAP_INVALID_ID;
        return true;
    }

    // note ports: one input, CLAP notes or MIDI
    static uint32_t note_ports_count(const clap_plugin*, bool isInput) { return isInput ? 1 : 0; }
    static bool note_ports_get(const clap_plugin*, uint32_t index, bool isInput, clap_note_port_info* info)
    {
        if (!isInput || index != 0) return false;
        info->id = 0;
        info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
        std::snprintf(info->name, sizeof(info->name), "%s", "Notes In");
        return true;
    }

    static bool state_save(const clap_plugin* p, const clap_ostream* s) { return ChameleonPlugin::From(p)->StateSave(s); }
    static bool state_load(const clap_plugin* p, const clap_istream* s) { return ChameleonPlugin::From(p)->StateLoad(s); }

    static uint32_t latency_get(const clap_plugin* p) { return ChameleonPlugin::From(p)->LatencyGet(); }

    // params: the slots
    static uint32_t params_count(const clap_plugin*) { return ChameleonPlugin::kSlots; }
    static bool params_get_info(const clap_plugin* p, uint32_t index, clap_param_info* info) { return ChameleonPlugin::From(p)->ParamsGetInfo(index, info); }
    static bool params_get_value(const clap_plugin* p, clap_id id, double* value) { return ChameleonPlugin::From(p)->ParamsGetValue(id, value); }
    static bool params_value_to_text(const clap_plugin* p, clap_id id, double value, char* out, uint32_t size)
    {
        return ChameleonPlugin::From(p)->ParamsValueToText(id, value, out, size);
    }
    static bool params_text_to_value(const clap_plugin* p, clap_id id, const char* text, double* value)
    {
        return ChameleonPlugin::From(p)->ParamsTextToValue(id, text, value);
    }
    static void params_flush(const clap_plugin* p, const clap_input_events* in, const clap_output_events* out) { ChameleonPlugin::From(p)->ParamsFlush(in, out); }

    // gui
    static bool gui_is_api_supported(const clap_plugin*, const char* api, bool isFloating)
    {
        const char* own = EditorWindow::PlatformApi();
        return !isFloating && own && api && std::strcmp(api, own) == 0;
    }
    static bool gui_get_preferred_api(const clap_plugin*, const char** api, bool* isFloating)
    {
        *api = EditorWindow::PlatformApi();
        *isFloating = false;
        return *api != nullptr;
    }
    static bool gui_create(const clap_plugin* p, const char* api, bool isFloating) { return ChameleonPlugin::From(p)->GuiCreate(api, isFloating); }
    static void gui_destroy(const clap_plugin* p) { ChameleonPlugin::From(p)->GuiDestroy(); }
    static bool gui_set_scale(const clap_plugin* p, double scale) { return ChameleonPlugin::From(p)->GuiSetScale(scale); }
    static bool gui_get_size(const clap_plugin* p, uint32_t* w, uint32_t* h) { return ChameleonPlugin::From(p)->GuiGetSize(w, h); }
    static bool gui_can_resize(const clap_plugin* p) { return ChameleonPlugin::From(p)->GuiCanResize(); }
    static bool gui_get_resize_hints(const clap_plugin* p, clap_gui_resize_hints* hints)
    {
        const bool can = ChameleonPlugin::From(p)->GuiCanResize();
        hints->can_resize_horizontally = can;
        hints->can_resize_vertically = can;
        hints->preserve_aspect_ratio = false;
        hints->aspect_ratio_width = 0;
        hints->aspect_ratio_height = 0;
        return true;
    }
    static bool gui_adjust_size(const clap_plugin* p, uint32_t* w, uint32_t* h) { return ChameleonPlugin::From(p)->GuiAdjustSize(w, h); }
    static bool gui_set_size(const clap_plugin* p, uint32_t w, uint32_t h) { return ChameleonPlugin::From(p)->GuiSetSize(w, h); }
    static bool gui_set_parent(const clap_plugin* p, const clap_window* window) { return ChameleonPlugin::From(p)->GuiSetParent(window); }
    static bool gui_set_transient(const clap_plugin*, const clap_window*) { return false; }
    static void gui_suggest_title(const clap_plugin*, const char*) {}
    static bool gui_show(const clap_plugin* p) { return ChameleonPlugin::From(p)->GuiShow(); }
    static bool gui_hide(const clap_plugin* p) { return ChameleonPlugin::From(p)->GuiHide(); }
};

namespace
{
const clap_plugin_audio_ports kAudioPorts = {ChameleonCallbacks::audio_ports_count, ChameleonCallbacks::audio_ports_get};
const clap_plugin_note_ports kNotePorts = {ChameleonCallbacks::note_ports_count, ChameleonCallbacks::note_ports_get};
const clap_plugin_state kState = {ChameleonCallbacks::state_save, ChameleonCallbacks::state_load};
const clap_plugin_timer_support kTimerSupport = {ChameleonCallbacks::timer_on_timer};
const clap_plugin_latency kLatency = {ChameleonCallbacks::latency_get};
const clap_plugin_params kParams = {ChameleonCallbacks::params_count,         ChameleonCallbacks::params_get_info,
                                    ChameleonCallbacks::params_get_value,     ChameleonCallbacks::params_value_to_text,
                                    ChameleonCallbacks::params_text_to_value, ChameleonCallbacks::params_flush};
const clap_plugin_gui kGui = {ChameleonCallbacks::gui_is_api_supported,
                              ChameleonCallbacks::gui_get_preferred_api,
                              ChameleonCallbacks::gui_create,
                              ChameleonCallbacks::gui_destroy,
                              ChameleonCallbacks::gui_set_scale,
                              ChameleonCallbacks::gui_get_size,
                              ChameleonCallbacks::gui_can_resize,
                              ChameleonCallbacks::gui_get_resize_hints,
                              ChameleonCallbacks::gui_adjust_size,
                              ChameleonCallbacks::gui_set_size,
                              ChameleonCallbacks::gui_set_parent,
                              ChameleonCallbacks::gui_set_transient,
                              ChameleonCallbacks::gui_suggest_title,
                              ChameleonCallbacks::gui_show,
                              ChameleonCallbacks::gui_hide};
} // namespace

// =====================================================================================
// Lifetime
// =====================================================================================

const clap_plugin_descriptor* ChameleonPlugin::Descriptor() { return &kDescriptor; }

const clap_plugin* ChameleonPlugin::Create(const clap_host* host)
{
    auto* self = new ChameleonPlugin(host);
    return &self->m_plugin;
}

ChameleonPlugin::ChameleonPlugin(const clap_host* host) : m_host(host)
{
    m_plugin.desc = &kDescriptor;
    m_plugin.plugin_data = this;
    m_plugin.init = ChameleonCallbacks::init;
    m_plugin.destroy = ChameleonCallbacks::destroy;
    m_plugin.activate = ChameleonCallbacks::activate;
    m_plugin.deactivate = ChameleonCallbacks::deactivate;
    m_plugin.start_processing = ChameleonCallbacks::start_processing;
    m_plugin.stop_processing = ChameleonCallbacks::stop_processing;
    m_plugin.reset = ChameleonCallbacks::reset;
    m_plugin.process = ChameleonCallbacks::process;
    m_plugin.get_extension = ChameleonCallbacks::get_extension;
    m_plugin.on_main_thread = ChameleonCallbacks::on_main_thread;
    m_events.reserve(kMaxEvents);
    m_paramChanges.reserve(kMaxEvents);
    m_editStore.resize(kMaxEvents);
}

ChameleonPlugin::~ChameleonPlugin()
{
    platform::StopTimer(m_idleTimer);
    McpHub::Instance().Unregister(this); // its renders end, its calls get an answer
    m_hostRequests.Shutdown(); // no rescans of a plugin the host is destroying
    CloseHostedEditor();
    m_editor.reset();
    m_previewJob.reset(); // its synth instance and render thread
    UnloadHosted();
    m_cloud.reset();
    if (--g_instances == 0)
    {
        SynthInstaller::Instance().Shutdown(); // it waits for scans
        PluginRegistry::Instance().Shutdown();
    }
}

bool ChameleonPlugin::Init()
{
    if (m_host && m_host->get_extension)
    {
        m_hostGui = static_cast<const clap_host_gui*>(m_host->get_extension(m_host, CLAP_EXT_GUI));
    }
    m_hostRequests.Init(m_host); // see clap_host_requests.h for the hosts that crash on some requests
    ++g_instances;
    m_idleTimer = platform::StartTimer(kIdleMs, [this] { Idle(); });
    McpHub::Instance().Register(this);
    PluginRegistry::Instance().Scan(); // new and changed plugins, in the background
    return true;
}

CloudSession& ChameleonPlugin::Cloud()
{
    if (!m_cloud)
        m_cloud = std::make_unique<CloudSession>([this] { m_hostRequests.RequestCallback(); });
    return *m_cloud;
}

const void* ChameleonPlugin::GetExtension(const char* id)
{
    if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &kAudioPorts;
    if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS)) return &kNotePorts;
    if (!std::strcmp(id, CLAP_EXT_STATE)) return &kState;
    if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT)) return &kTimerSupport;
    if (!std::strcmp(id, CLAP_EXT_LATENCY)) return &kLatency;
    if (!std::strcmp(id, CLAP_EXT_PARAMS)) return &kParams;
    if (!std::strcmp(id, CLAP_EXT_GUI) && EditorWindow::PlatformApi()) return &kGui;
    return nullptr;
}

void ChameleonPlugin::SetStatus(std::string text, bool error)
{
    m_status = std::move(text);
    m_statusError = error;
}

// =====================================================================================
// Activation and audio
// =====================================================================================

bool ChameleonPlugin::Activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames)
{
    m_sampleRate = sampleRate;
    m_minFrames = std::max<uint32_t>(1, minFrames);
    m_maxFrames = std::max<uint32_t>(m_minFrames, maxFrames);
    m_active = true;
    m_samplePos = 0;
    m_scratch.assign(m_maxFrames, 0.0f);
    uint32_t latency = 0;
    if (m_hosted)
    {
        if (!m_hosted->Activate(m_sampleRate, m_minFrames, m_maxFrames))
            SetStatus(m_hosted->Desc().name + " could not start at this sample rate", true);
        else
            latency = m_hosted->Latency();
    }
    if (latency != m_reportedLatency)
    {
        m_reportedLatency = latency;
        m_hostRequests.LatencyChanged();
    }
    return true;
}

void ChameleonPlugin::Deactivate()
{
    {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        if (m_live && m_liveStarted) m_live->StopProcessing();
        m_liveStarted = false;
    }
    if (m_hosted && m_hosted->IsActive()) m_hosted->Deactivate();
    m_active = false;
}

bool ChameleonPlugin::StartProcessing() { return true; }

void ChameleonPlugin::StopProcessing()
{
    // audio thread
    std::unique_lock<std::mutex> lock(m_audioMutex, std::try_to_lock);
    if (lock.owns_lock() && m_live && m_liveStarted)
    {
        m_live->StopProcessing();
        m_liveStarted = false;
    }
}

void ChameleonPlugin::Reset() {}

namespace
{
uint8_t Channel(int16_t ch) { return uint8_t(ch >= 0 && ch < 16 ? ch : 0); }

/// The DAW's transport. samplePos: where the last block left off. A synth gets the place in beats,
/// seconds and samples whatever the DAW gave: a timeline it left out follows from the other one.
void ReadTransport(const clap_event_transport* t, double sampleRate, int64_t samplePos, host::Transport& out)
{
    out.valid = true;
    out.playing = (t->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
    out.recording = (t->flags & CLAP_TRANSPORT_IS_RECORDING) != 0;
    if ((t->flags & CLAP_TRANSPORT_HAS_TEMPO) && t->tempo > 0.0) out.tempo = t->tempo;
    const bool hasBeats = (t->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) != 0;
    const bool hasSeconds = (t->flags & CLAP_TRANSPORT_HAS_SECONDS_TIMELINE) != 0;
    if (hasBeats)
    {
        out.songPosBeats = double(t->song_pos_beats) / double(CLAP_BEATTIME_FACTOR);
        out.barStartBeats = double(t->bar_start) / double(CLAP_BEATTIME_FACTOR);
        out.loopStartBeats = double(t->loop_start_beats) / double(CLAP_BEATTIME_FACTOR);
        out.loopEndBeats = double(t->loop_end_beats) / double(CLAP_BEATTIME_FACTOR);
        out.barNumber = t->bar_number;
    }
    if (t->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE)
    {
        out.timeSigNum = t->tsig_num;
        out.timeSigDenom = t->tsig_denom;
    }
    out.looping = (t->flags & CLAP_TRANSPORT_IS_LOOP_ACTIVE) != 0;

    const double secondsPerBeat = 60.0 / out.tempo;
    if (hasSeconds)
    {
        out.songPosSeconds = double(t->song_pos_seconds) / double(CLAP_SECTIME_FACTOR);
        out.loopStartSeconds = double(t->loop_start_seconds) / double(CLAP_SECTIME_FACTOR);
        out.loopEndSeconds = double(t->loop_end_seconds) / double(CLAP_SECTIME_FACTOR);
    }
    else
        out.songPosSeconds = hasBeats ? out.songPosBeats * secondsPerBeat : double(samplePos) / sampleRate;
    if (!hasBeats)
    {
        out.songPosBeats = out.songPosSeconds / secondsPerBeat;
        out.loopStartBeats = out.loopStartSeconds / secondsPerBeat;
        out.loopEndBeats = out.loopEndSeconds / secondsPerBeat;
        out.FindBar();
    }
    else if (out.barNumber == 0) // the VST3 wrapper gives the bar's start and no number
        out.barNumber = int32_t(std::floor(out.barStartBeats / out.BeatsPerBar() + 0.5));
    if (out.loopEndSeconds <= out.loopStartSeconds) // the VST3 wrapper gives the loop in beats only
    {
        out.loopStartSeconds = out.loopStartBeats * secondsPerBeat;
        out.loopEndSeconds = out.loopEndBeats * secondsPerBeat;
    }
    out.samplePos = int64_t(std::llround(out.songPosSeconds * sampleRate));
}
} // namespace

void ChameleonPlugin::MeasurePeaks(float* const* out, int channels, uint32_t frames)
{
    bool clipped = false;
    for (int c = 0; c < channels; ++c)
    {
        float peak = 0.0f;
        for (uint32_t i = 0; i < frames; ++i) peak = std::max(peak, std::fabs(out[c][i]));
        if (!(peak < 1e30f)) peak = 1e30f; // NaN and inf count as a clip, not as a number
        clipped |= peak > 1.0f;
        // the editor resets it between the load and the store at worst: one block is lost
        if (peak > m_outPeak[c].load(std::memory_order_relaxed)) m_outPeak[c].store(peak, std::memory_order_relaxed);
    }
    if (channels == 1 && m_outPeak[0].load(std::memory_order_relaxed) > m_outPeak[1].load(std::memory_order_relaxed))
        m_outPeak[1].store(m_outPeak[0].load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (clipped) m_outClipped.store(true, std::memory_order_relaxed);
}

ChameleonPlugin::OutputPeaks ChameleonPlugin::TakeOutputPeaks()
{
    OutputPeaks r;
    for (int c = 0; c < 2; ++c) r.peak[c] = m_outPeak[c].exchange(0.0f, std::memory_order_relaxed);
    r.clipped = m_outClipped.exchange(false, std::memory_order_relaxed);
    return r;
}

clap_process_status ChameleonPlugin::Process(const clap_process* pr)
{
    const uint32_t frames = pr->frames_count;
    float* out[2] = {nullptr, nullptr};
    if (pr->audio_outputs_count > 0 && pr->audio_outputs[0].data32)
    {
        const auto& port = pr->audio_outputs[0];
        out[0] = port.data32[0];
        out[1] = port.channel_count > 1 ? port.data32[1] : nullptr;
    }
    auto silence = [&] {
        for (float* ch : out)
            if (ch) std::memset(ch, 0, sizeof(float) * frames);
        if (pr->audio_outputs_count > 0) pr->audio_outputs[0].constant_mask = 3;
    };

    std::unique_lock<std::mutex> lock(m_audioMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_live || !m_live->IsActive() || !out[0])
    {
        silence();
        return CLAP_PROCESS_CONTINUE;
    }
    if (!m_liveStarted)
    {
        m_live->StartProcessing();
        m_liveStarted = true;
        m_patterns.Resync(); // another synth, or one that was restarted: it holds none of the notes
    }

    host::ProcessBlock block;
    block.frames = frames;
    block.out[0] = out[0];
    block.out[1] = out[1] ? out[1] : (m_scratch.size() >= frames ? m_scratch.data() : out[0]); // a mono host

    m_events.clear();
    const clap_input_events* in = pr->in_events;
    const uint32_t n = in ? in->size(in) : 0;
    for (uint32_t i = 0; i < n && m_events.size() < kMaxEvents; ++i)
    {
        const clap_event_header* h = in->get(in, i);
        if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
        host::MidiEvent e;
        e.time = std::min(h->time, frames ? frames - 1 : 0);
        switch (h->type)
        {
        case CLAP_EVENT_NOTE_ON:
        case CLAP_EVENT_NOTE_OFF:
        case CLAP_EVENT_NOTE_CHOKE:
        {
            const auto* ev = reinterpret_cast<const clap_event_note*>(h);
            if (ev->key < 0 || ev->key > 127) continue;
            const bool on = h->type == CLAP_EVENT_NOTE_ON;
            const int vel = int(std::lround(std::clamp(ev->velocity, 0.0, 1.0) * 127.0));
            e.data[0] = uint8_t((on ? 0x90 : 0x80) | Channel(ev->channel));
            e.data[1] = uint8_t(ev->key);
            e.data[2] = uint8_t(on ? std::max(1, vel) : vel);
            m_events.push_back(e);
            break;
        }
        case CLAP_EVENT_MIDI:
        {
            const auto* ev = reinterpret_cast<const clap_event_midi*>(h);
            std::memcpy(e.data, ev->data, 3);
            m_events.push_back(e);
            break;
        }
        default: break;
        }
    }
    host::Transport auditionTransport;
    const bool auditioning = m_audition.Fill(m_events, frames, m_sampleRate, auditionTransport);
    int quiet = m_quiet.load();
    if (quiet == kSettles && std::chrono::steady_clock::now() >= m_quietUntil.load() && m_quiet.compare_exchange_strong(quiet, kPlays)) quiet = kPlays;
    if (quiet != kPlays) // a note begun now would go on in the preset with a voice of the start sound
        m_events.erase(std::remove_if(m_events.begin(), m_events.end(), [](const host::MidiEvent& e) { return (e.data[0] & 0xF0) == 0x90 && e.data[2] > 0; }),
                       m_events.end());
    bool hasTempo = false;
    if (pr->transport)
    {
        ReadTransport(pr->transport, m_sampleRate, m_samplePos, block.transport);
        m_samplePos = block.transport.samplePos;
        hasTempo = (pr->transport->flags & CLAP_TRANSPORT_HAS_TEMPO) && pr->transport->tempo > 0.0;
    }
    m_dawTempo.store(hasTempo ? block.transport.tempo : 0.0, std::memory_order_relaxed);
    block.transport.samplePos = m_samplePos;
    if (!block.transport.valid || block.transport.playing) m_samplePos += frames;
    m_patterns.Fill(m_events, frames, m_sampleRate, block.transport, hasTempo, quiet != kPlays);
    if (auditioning) block.transport = auditionTransport; // the synth plays it as the offline render does
    CollectParamChanges(in, frames);
    host::EditSink edits{m_editStore.data(), uint32_t(m_editStore.size()), 0};
    TakeMcpChanges(edits);
    block.params = m_paramChanges.data();
    block.paramCount = uint32_t(m_paramChanges.size());
    block.edits = &edits;
    std::stable_sort(m_events.begin(), m_events.end(), [](const host::MidiEvent& a, const host::MidiEvent& b) { return a.time < b.time; });
    block.events = m_events.data();
    block.eventCount = uint32_t(m_events.size());

    m_live->Process(block);
    if (quiet != kPlays)
    {
        for (float* ch : block.out) std::memset(ch, 0, sizeof(float) * frames);
    }
    MeasurePeaks(block.out, out[1] ? 2 : 1, frames);
    EmitEdits(edits, pr->out_events);
    if (pr->audio_outputs_count > 0) pr->audio_outputs[0].constant_mask = 0;
    return CLAP_PROCESS_CONTINUE;
}

// =====================================================================================
// Parameters: the slots
// =====================================================================================

double ChameleonPlugin::ToSlot(const Slot& s, double plain)
{
    if (s.max <= s.min) return 0.0;
    return std::clamp((plain - s.min) / (s.max - s.min), 0.0, 1.0);
}

double ChameleonPlugin::FromSlot(const Slot& s, double normalized)
{
    const double v = std::clamp(normalized, 0.0, 1.0);
    if (s.steps > 0) return s.min + std::round(v * s.steps) * (s.max - s.min) / s.steps;
    return s.min + v * (s.max - s.min);
}

void ChameleonPlugin::CollectParamChanges(const clap_input_events* in, uint32_t frames)
{
    m_paramChanges.clear();
    const uint32_t n = in ? in->size(in) : 0;
    for (uint32_t i = 0; i < n && m_paramChanges.size() < m_paramChanges.capacity(); ++i)
    {
        const clap_event_header* h = in->get(in, i);
        if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID || h->type != CLAP_EVENT_PARAM_VALUE) continue;
        const auto* ev = reinterpret_cast<const clap_event_param_value*>(h);
        if (ev->param_id >= kSlots) continue;
        const Slot& slot = m_slots[ev->param_id];
        if (!slot.mapped) continue;
        m_paramChanges.push_back({frames ? std::min(h->time, frames - 1) : 0, slot.id, FromSlot(slot, ev->value)});
    }
    std::stable_sort(m_paramChanges.begin(), m_paramChanges.end(), [](const host::ParamChange& a, const host::ParamChange& b) { return a.time < b.time; });
}

void ChameleonPlugin::EmitEdits(const host::EditSink& edits, const clap_output_events* out)
{
    auto pushValue = [out](uint32_t slot, double value) {
        clap_event_param_value ev{};
        ev.header = {sizeof(ev), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
        ev.param_id = slot;
        ev.note_id = -1;
        ev.port_index = -1;
        ev.channel = -1;
        ev.key = -1;
        ev.value = value;
        out->try_push(out, &ev.header);
    };
    auto pushGesture = [out](uint32_t slot, bool begin) {
        clap_event_param_gesture ev{};
        ev.header = {sizeof(ev), 0, CLAP_CORE_EVENT_SPACE_ID, uint16_t(begin ? CLAP_EVENT_PARAM_GESTURE_BEGIN : CLAP_EVENT_PARAM_GESTURE_END), 0};
        ev.param_id = slot;
        out->try_push(out, &ev.header);
    };
    // removes id from the unmapped gestures still open; true when it was there
    auto closeGesture = [this](uint32_t id) {
        for (uint32_t i = 0; i < m_openCount; ++i)
            if (m_openGestures[i] == id)
            {
                m_openGestures[i] = m_openGestures[--m_openCount];
                return true;
            }
        return false;
    };

    // Knobs that got a slot after their first touch: that touch never reached the host, so it
    // hears it now. A DAW that learns parameters from edits (Live's Configure) then picks the knob
    // up on the first touch. A gesture still going on is left open: its end comes as usual.
    for (Assigned a; out && m_assigned.Pop(a);)
    {
        if (a.slot >= kSlots || !m_slots[a.slot].mapped) continue;
        const bool open = closeGesture(m_slots[a.slot].id);
        pushGesture(a.slot, true);
        pushValue(a.slot, ToSlot(m_slots[a.slot], a.value));
        if (!open) pushGesture(a.slot, false);
    }

    for (uint32_t i = 0; i < edits.count; ++i)
    {
        const host::ParamEdit& e = edits.data[i];
        uint32_t slot = kSlots;
        for (uint32_t s = 0; s < kSlots; ++s)
            if (m_slots[s].mapped && m_slots[s].id == e.id)
            {
                slot = s;
                break;
            }
        if (slot == kSlots)
        {
            // a knob with no slot yet: the main thread gives it one (AssignTouched)
            if (e.kind == host::ParamEdit::Begin)
            {
                closeGesture(e.id); // once, however many begins
                if (m_openCount < m_openGestures.size()) m_openGestures[m_openCount++] = e.id;
            }
            else if (e.kind == host::ParamEdit::End)
                closeGesture(e.id);
            // Only a gesture is a touch: a value alone is the synth moving its own parameters
            // (a preset or state it loads, its modulation), which would fill every slot.
            if (e.kind == host::ParamEdit::Begin && e.id != m_lastTouched && m_touched.Push(e.id)) m_lastTouched = e.id;
            continue;
        }
        if (!out) continue;
        if (e.kind == host::ParamEdit::Value)
            pushValue(slot, ToSlot(m_slots[slot], e.value));
        else
            pushGesture(slot, e.kind == host::ParamEdit::Begin);
    }
}

void ChameleonPlugin::ParamsFlush(const clap_input_events* in, const clap_output_events* out)
{
    // main thread while inactive, else the audio thread; never during Process
    std::unique_lock<std::mutex> lock(m_audioMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_live) return;
    CollectParamChanges(in, 1);
    host::EditSink edits{m_editStore.data(), uint32_t(m_editStore.size()), 0};
    TakeMcpChanges(edits);
    m_live->FlushParams(m_paramChanges.data(), uint32_t(m_paramChanges.size()), edits);
    EmitEdits(edits, out);
}

void ChameleonPlugin::TakeMcpChanges(host::EditSink& edits)
{
    uint64_t taken = 0;
    size_t at = 0;
    for (host::ParamChange c; m_mcpChanges.Pop(c); ++taken)
    {
        c.time = 0;
        if (m_paramChanges.size() < m_paramChanges.capacity()) m_paramChanges.insert(m_paramChanges.begin() + ptrdiff_t(at++), c);
        for (const Slot& s : m_slots)
            if (s.mapped && s.id == c.id)
            {
                edits.Push({host::ParamEdit::Begin, c.id, c.value});
                edits.Push({host::ParamEdit::Value, c.id, c.value});
                edits.Push({host::ParamEdit::End, c.id, c.value});
                break;
            }
    }
    if (taken) m_mcpApplied.fetch_add(taken);
}

bool ChameleonPlugin::ParamsGetInfo(uint32_t index, clap_param_info* info)
{
    if (index >= kSlots) return false;
    *info = {};
    info->id = index;
    info->flags = CLAP_PARAM_IS_AUTOMATABLE;
    info->min_value = 0.0;
    info->max_value = 1.0;
    info->default_value = 0.0;
    const Slot& slot = m_slots[index];
    const auto found = slot.mapped ? m_paramIndex.find(slot.id) : m_paramIndex.end();
    if (found != m_paramIndex.end())
        std::snprintf(info->name, sizeof(info->name), "%s", m_params[found->second].name.c_str());
    else
        std::snprintf(info->name, sizeof(info->name), "Unassigned %u", index + 1);
    return true;
}

bool ChameleonPlugin::ParamsGetValue(clap_id id, double* value)
{
    *value = 0.0;
    if (id >= kSlots) return false;
    const Slot& slot = m_slots[id];
    double plain = 0.0;
    if (slot.mapped && m_hosted && m_hosted->GetParamValue(slot.id, plain)) *value = ToSlot(slot, plain);
    return true;
}

bool ChameleonPlugin::ParamsValueToText(clap_id id, double value, char* out, uint32_t size)
{
    if (id >= kSlots || !size) return false;
    const Slot& slot = m_slots[id];
    std::string text;
    if (!slot.mapped || !m_hosted)
        text = "-";
    else if (!m_hosted->ParamToText(slot.id, FromSlot(slot, value), text))
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f", FromSlot(slot, value));
        text = buf;
    }
    std::snprintf(out, size, "%s", text.c_str());
    return true;
}

bool ChameleonPlugin::ParamsTextToValue(clap_id id, const char* text, double* value)
{
    if (id >= kSlots || !text) return false;
    const Slot& slot = m_slots[id];
    double plain = 0.0;
    if (!slot.mapped || !m_hosted || !m_hosted->ParamFromText(slot.id, text, plain)) return false;
    *value = ToSlot(slot, plain);
    return true;
}

void ChameleonPlugin::Rescan(clap_param_rescan_flags flags)
{
    m_hostRequests.RescanParams(flags);
}

void ChameleonPlugin::MapParams(const std::vector<int64_t>* saved)
{
    m_params = m_hosted ? m_hosted->Params() : std::vector<host::ParamInfo>{};
    m_paramIndex.clear();
    for (size_t i = 0; i < m_params.size(); ++i) m_paramIndex.emplace(m_params[i].id, i);
    auto slotFor = [](const host::ParamInfo& p) { return Slot{true, p.id, p.min, p.max, p.whole ? p.steps : 0}; };
    std::array<Slot, kSlots> next{};
    if (saved)
    {
        for (size_t s = 0; s < std::min<size_t>(kSlots, saved->size()); ++s)
        {
            const int64_t id = (*saved)[s];
            const auto found = id >= 0 ? m_paramIndex.find(uint32_t(id)) : m_paramIndex.end();
            if (found != m_paramIndex.end()) next[s] = slotFor(m_params[found->second]);
        }
    }
    else
        for (size_t s = 0; s < std::min<size_t>(kDefaultSlots, m_params.size()); ++s) next[s] = slotFor(m_params[s]);
    {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        m_slots = next;
    }
    Rescan(CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_TEXT);
}

std::vector<int64_t> ChameleonPlugin::SlotMap() const
{
    std::vector<int64_t> out(kSlots, -1);
    for (uint32_t s = 0; s < kSlots; ++s)
        if (m_slots[s].mapped) out[s] = m_slots[s].id;
    return out;
}

uint32_t ChameleonPlugin::MappedSlots() const
{
    return uint32_t(std::count_if(m_slots.begin(), m_slots.end(), [](const Slot& s) { return s.mapped; }));
}

void ChameleonPlugin::TakeTouched()
{
    std::vector<uint32_t> ids;
    for (uint32_t id; m_touched.Pop(id);) ids.push_back(id);
    if (ids.empty()) return;
    // Some synths send a gesture for every parameter of a preset they load, which would take all
    // the slots. The user's touch comes while the synth's editor is in view, not right after a
    // load, and of a knob or two at a time.
    const auto now = std::chrono::steady_clock::now();
    if (now - m_touchesSince > std::chrono::milliseconds(500))
    {
        m_touchesSince = now;
        m_touches = 0;
    }
    m_touches += ids.size();
    const bool users = m_view == View::Plugin && m_hosted && m_hosted->EditorOpen() && m_touches <= 4 &&
                       now - m_hosted->LastLoad() > std::chrono::seconds(1);
    if (!users)
    {
        m_lastTouched = UINT32_MAX; // the user's own touch of the same knob counts later
        return;
    }
    for (uint32_t id : ids) AssignTouched(id);
}

void ChameleonPlugin::AssignTouched(uint32_t id)
{
    const auto found = m_paramIndex.find(id);
    if (found == m_paramIndex.end()) return; // not automatable
    for (const Slot& s : m_slots)
        if (s.mapped && s.id == id) return;
    const auto free = std::find_if(m_slots.begin(), m_slots.end(), [](const Slot& s) { return !s.mapped; });
    if (free == m_slots.end())
    {
        // nothing failed: the knob works, only the DAW does not see it
        SetStatus(m_params[found->second].name + " cannot be automated: all " + std::to_string(kSlots) +
                      " automation slots are taken. Load the synth again to free them.",
                  false);
        return;
    }
    const host::ParamInfo& p = m_params[found->second];
    {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        *free = Slot{true, p.id, p.min, p.max, p.whole ? p.steps : 0};
    }
    Rescan(CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_VALUES);
    // tell the host about the touch that assigned it (EmitEdits): in the next process or flush
    double plain = 0.0;
    if (m_hosted && m_hosted->GetParamValue(p.id, plain) && m_assigned.Push({uint32_t(free - m_slots.begin()), plain}))
        m_hostRequests.RequestParamFlush();
    SetStatus(p.name + " can be automated now (parameter " + std::to_string(free - m_slots.begin() + 1) + ")", false);
    MarkDirty();
}

// =====================================================================================
// Hosting
// =====================================================================================

void ChameleonPlugin::WireCallbacks(host::HostedPlugin& p)
{
    p.onStateDirty = [this] { m_dirtyFromHosted = true; };
    p.onRestartRequested = [this] { m_restartFromHosted = true; };
    p.onParamsChanged = [this](bool listChanged) { m_hostedParamsChanged.fetch_or(listChanged ? 2 : 1); };
    p.onEditorResize = [this](uint32_t w, uint32_t h) {
        // main thread (CLAP gui.request_resize, VST3 IPlugFrame::resizeView)
        m_hostedWidth = w;
        m_hostedHeight = h;
        if (m_view == View::Plugin) RequestEditorSize();
        LayoutEditor();
    };
}

bool ChameleonPlugin::LoadHosted(const host::PluginDesc& desc, std::string& error)
{
    auto next = host::LoadPlugin(desc, error);
    if (!next)
    {
        SetStatus("Cannot load " + desc.name + ": " + error, true);
        return false;
    }
    WireCallbacks(*next);
    if (m_active && !next->Activate(m_sampleRate, m_minFrames, m_maxFrames))
    {
        error = "it could not start at this sample rate";
        SetStatus("Cannot load " + desc.name + ": " + error, true);
        return false;
    }
    Swap(std::move(next));
    m_missing = {};
    m_missingReason.clear();
    m_preset = {};
    SetStatus("Loaded " + desc.name + " (" + (desc.format == host::Format::Clap ? "CLAP" : "VST3") + "), " + std::to_string(MappedSlots()) +
                  " of its parameters can be automated; touch a knob in its editor to add one",
              false);
    MarkDirty();
    return true;
}

void ChameleonPlugin::UnloadHosted()
{
    Swap(nullptr);
    m_preset = {};
}

void ChameleonPlugin::Swap(std::unique_ptr<host::HostedPlugin> next)
{
    CloseHostedEditor();
    std::unique_ptr<host::HostedPlugin> old = std::move(m_hosted);
    m_hosted = std::move(next);
    {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        if (m_live && m_liveStarted) m_live->StopProcessing();
        m_live = m_hosted.get();
        m_liveStarted = false;
        m_quiet.store(m_quietSwaps ? kSilent : kPlays);
    }
    if (old)
    {
        if (old->IsActive()) old->Deactivate();
        old.reset();
    }
    m_hostedWidth = m_hostedHeight = 0;
    MapParams(nullptr);
    if (m_editor) OpenHostedEditor();
    CheckLatency();
}

void ChameleonPlugin::TestSwitch()
{
    // Development aid: SCC_SWITCH_SYNTH=<CLAP id>|<module>|<preset file> loads that synth for that preset
    // while the DAW plays, as a click on a preset of another synth does (tests).
    static const char* const spec = std::getenv("SCC_SWITCH_SYNTH");
    static bool done = false;
    if (!spec || done || !m_active) return;
    done = true;
    const std::string s = spec;
    const size_t a = s.find('|'), b = s.find('|', a + 1);
    if (a == std::string::npos || b == std::string::npos) return;
    host::PluginDesc desc;
    desc.format = host::Format::Clap;
    desc.id = desc.name = s.substr(0, a);
    desc.path = s.substr(a + 1, b - a - 1);
    PresetInfo info;
    info.path = s.substr(b + 1);
    info.title = "Test";
    std::string error;
    const QuietSwaps quiet(*this);
    if (LoadHosted(desc, error)) ApplyPreset(info, error);
}

ChameleonPlugin::QuietSwaps::~QuietSwaps()
{
    p.m_quietSwaps = false;
    p.m_quietUntil.store(std::chrono::steady_clock::now() + kSettleTime);
    int silent = kSilent;
    p.m_quiet.compare_exchange_strong(silent, kSettles);
}

void ChameleonPlugin::CheckLatency()
{
    if (!m_active) return;
    const uint32_t now = m_hosted && m_hosted->IsActive() ? m_hosted->Latency() : 0;
    if (now != m_reportedLatency) m_hostRequests.RequestRestart();
}

void ChameleonPlugin::RestartHosted()
{
    if (!m_hosted || !m_active) return;
    {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        if (m_live && m_liveStarted) m_live->StopProcessing();
        m_liveStarted = false;
    }
    if (m_hosted->IsActive()) m_hosted->Deactivate();
    m_hosted->Activate(m_sampleRate, m_minFrames, m_maxFrames);
    CheckLatency();
}

bool ChameleonPlugin::ApplyPreset(const PresetInfo& preset, std::string& error)
{
    if (!m_hosted)
    {
        error = "no plugin is loaded";
        SetStatus("Cannot apply " + preset.title + ": " + error, true);
        return false;
    }
    m_hosted->NameNext(preset.title);
    if (!m_hosted->LoadPresetFile(preset.path, error))
    {
        if (!m_hosted->LoadMessage().empty()) error += " (" + m_hosted->LoadMessage() + ")";
        SetStatus("Cannot apply " + preset.title + ": " + error, true);
        return false;
    }
    m_preset = preset;
    m_patterns.Resync(); // the new sound may have cut the notes that sounded
    // a synth may say "corrupted" in a box of its own and still report success
    if (const std::string& said = m_hosted->LoadMessage(); !said.empty())
        SetStatus(m_hosted->Desc().name + " on " + preset.title + ": " + said, true);
    else
        SetStatus(preset.title + " applied", false);
    Rescan(CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_TEXT);
    MarkDirty();
    return true;
}

bool ChameleonPlugin::RenamePreset(const std::string& nameIn, bool& inSynth, std::string& error)
{
    inSynth = false;
    std::string name = nameIn;
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
    name.erase(0, std::min(name.size(), name.find_first_not_of(" \t\r\n")));
    if (name.empty())
    {
        error = "the name is empty";
        return false;
    }
    if (name.size() > 100)
    {
        error = "the name is longer than 100 characters, the most sample.cloud takes for a title";
        return false;
    }
    if (!m_hosted)
    {
        error = "no synth is loaded";
        return false;
    }
    // into the synth's own state, then read back: a synth may keep its name elsewhere as well
    std::vector<uint8_t> before, own;
    if (m_hosted->SaveState(before) && m_hosted->SaveOwnState(own) && WritePatchName(own, name))
    {
        std::vector<uint8_t> check;
        inSynth = m_hosted->LoadOwnState(own) && m_hosted->SaveOwnState(check) &&
                  (ReadPatchInfo(check).name == name || IsPlaceholderPatchName(name));
        if (!inSynth) m_hosted->LoadState(before);
        m_hostedParamsChanged.fetch_or(1);
    }
    m_preset.title = name;
    m_renamedTo = name;
    SetStatus("Named " + name, false);
    MarkDirty();
    return true;
}

bool ChameleonPlugin::StartUpload(PresetUpload form, const std::vector<UploadRender>& renders, int64_t previewBytes, std::string& error)
{
    m_uploadPrepareError.clear();
    StopListening();
    if (renders.empty() || renders.front().name != "preview")
    {
        error = "Nothing to render for the preview";
        return false;
    }
    if (!m_hosted)
    {
        error = "Load a synth first";
        return false;
    }
    if (UploadPreparing())
    {
        error = "An upload is being prepared already";
        return false;
    }
    // A pattern may hold a wheel or a pedal, which some synths save with the sound: back at rest first.
    // A DAW that does not run the plugin now never gets to it, so not for long.
    StopPattern();
    for (int i = 0; i < 20 && m_patterns.LettingGo(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::string ext;
    if (!m_hosted->SavePreset(form.preset, ext))
    {
        error = m_hosted->Desc().name + " did not save its current sound";
        return false;
    }
    if (form.preset.size() > 8u * 1024 * 1024)
    {
        error = "The preset is larger than 8 MB, the most sample.cloud takes";
        return false;
    }
    // a file name from the title: what people get when they download it
    std::string base;
    for (const char c : form.title)
        base += (std::strchr("<>:\"/\\|?*", c) || static_cast<unsigned char>(c) < 32) ? '_' : c;
    while (!base.empty() && (base.back() == ' ' || base.back() == '.')) base.pop_back();
    if (base.empty()) base = "Preset";
    form.filename = base + ext;
    const auto& d = m_hosted->Desc();
    form.pluginFormat = host::FormatName(d.format);
    form.pluginId = d.id;
    form.pluginName = d.name;
    form.pluginVendor = d.vendor;
    form.pluginVersion = d.version;
    form.phrase = renders.front().phrase;
    form.root = renders.front().root;
    form.sequence = renders.front().sequence;

    // the preview comes from the saved file, so it also shows the file brings the sound back
    std::error_code ec;
    const auto dir = std::filesystem::u8path(CloudSession::DataFolder()) / "upload";
    std::filesystem::create_directories(dir, ec);
    const auto path = dir / ("preset" + ext);
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(form.preset.data()), std::streamsize(form.preset.size()));
        if (!f)
        {
            error = "Cannot write the preset file (" + path.u8string() + ")";
            return false;
        }
    }
    if (!m_previewJob) m_previewJob = std::make_unique<PreviewJob>();
    const int rate = m_active && m_sampleRate >= 8000.0 ? int(std::lround(m_sampleRate)) : PreviewJob::kRate;
    std::vector<PreviewJob::Spec> specs;
    for (const auto& r : renders) specs.push_back({r.name, r.phrase, r.root, r.notes, r.tailMax, r.tempo});
    if (!m_previewJob->Start(d, path.u8string(), std::move(specs), rate, error)) return false;
    m_pendingUpload = std::make_unique<PresetUpload>(std::move(form));
    m_uploadFrom = {d.id, m_preset.assetId, m_preset.title, m_preset.path};
    m_pendingPreviewBytes = previewBytes;
    return true;
}

bool ChameleonPlugin::Listen(const UploadRender& preview)
{
    if (!m_hosted || !m_active) return false;
    StopPattern();
    Audition::Take take(preview.notes, preview.tempo, preview.tailMax); // freed after the lock, as the old one
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_audition.Start(take);
    return true;
}

void ChameleonPlugin::StopListening()
{
    if (!m_audition.Playing()) return;
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_audition.Stop();
}

void ChameleonPlugin::SetPattern(std::shared_ptr<const Pattern> p)
{
    m_pattern.pattern = std::move(p);
    if (!m_patterns.Playing()) return;
    if (m_pattern.pattern) PlayPattern();
    else StopPattern();
}

void ChameleonPlugin::SetPatternSettings(const PatternSettings& s)
{
    const PatternSettings old = std::exchange(m_pattern.settings, s);
    if (!m_pattern.pattern) return;
    m_patterns.SetTempo(s.bpm > 0.0 ? s.bpm : m_pattern.pattern->bpm, s.followDaw);
    if (!m_patterns.Playing() || (old.tonic == s.tonic && old.octave == s.octave && old.roll == s.roll)) return;
    PatternPlayer::Loop loop(*m_pattern.pattern, s.For(*m_pattern.pattern)); // the one before is freed after the lock
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_patterns.Change(loop);
}

bool ChameleonPlugin::PlayPattern()
{
    if (!m_pattern.pattern || !m_hosted || !m_active) return false;
    StopListening();
    const PatternSettings& s = m_pattern.settings;
    m_patterns.SetTempo(s.bpm > 0.0 ? s.bpm : m_pattern.pattern->bpm, s.followDaw);
    PatternPlayer::Loop loop(*m_pattern.pattern, s.For(*m_pattern.pattern));
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_patterns.Play(loop);
    return true;
}

void ChameleonPlugin::StopPattern()
{
    if (!m_patterns.Playing()) return;
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_patterns.Stop();
}

double ChameleonPlugin::PatternTempo() const
{
    const PatternSettings& s = m_pattern.settings;
    if (const double daw = m_dawTempo; s.followDaw && daw > 0.0) return daw;
    return s.bpm > 0.0 ? s.bpm : m_pattern.pattern ? m_pattern.pattern->bpm : 120.0;
}

void ChameleonPlugin::FollowPreset(bool deleted, const std::string& assetId, const std::string& title, int revision)
{
    if (deleted)
    {
        // the sound stays, only it is no preset of sample.cloud's any more
        if (m_preset.assetId != assetId) return;
        m_preset.assetId.clear();
        m_preset.revision = 0;
        return MarkDirty();
    }
    // The sound uploaded is that preset now, so the next upload can update it; unless another synth
    // or preset was loaded while it went up.
    if (!m_hosted || m_uploadFrom != std::array<std::string, 4>{m_hosted->Desc().id, m_preset.assetId, m_preset.title, m_preset.path}) return;
    m_preset.assetId = assetId;
    m_preset.revision = revision;
    if (m_preset.title.empty()) m_preset.title = title;
    MarkDirty();
}

ChameleonPlugin::UploadDefaults ChameleonPlugin::CurrentUploadDefaults()
{
    // The synth's own state knows the patch picked in its editor; the preset Chameleon applied comes next.
    PatchInfo patch;
    if (m_hosted)
    {
        std::vector<uint8_t> state;
        if (m_hosted->SaveState(state)) patch = ReadPatchInfo(state);
    }
    // a name given in Chameleon (set_preset_name) wins over the synth's
    if (PresetRenamed()) patch.name.clear();
    UploadDefaults d;
    d.titleFromSynth = !patch.name.empty();
    d.title = d.titleFromSynth ? patch.name : m_preset.title;
    d.description = patch.comment;
    d.patchAuthor = patch.author;
    // The synth's category can be a word of its own (Surge XT says "Drag & Drop" for a dropped file);
    // the folder of the preset file often names one too ("Leads/Acidofil.fxp").
    if (!patch.category.empty()) d.categoryHints.push_back(patch.category);
    if (!m_preset.path.empty()) d.categoryHints.push_back(std::filesystem::u8path(m_preset.path).parent_path().filename().u8string());
    return d;
}

void ChameleonPlugin::FillUploadForm(const UploadFormFill& fill)
{
    m_uploadFill = std::make_unique<UploadFormFill>(fill);
    // The draft as the editor will make it (EditorUi::ApplyUploadFill: a fresh form, the fill over it),
    // so a project saved before the editor opens keeps it too.
    const UploadDefaults d = CurrentUploadDefaults();
    UploadDraft draft;
    draft.openedFor = UploadKey(d);
    draft.title = fill.title.value_or(d.title);
    draft.description = fill.description.value_or(d.description);
    if (fill.tags)
        for (const auto& t : *fill.tags) draft.tags += (draft.tags.empty() ? "" : ", ") + t;
    draft.category = fill.category;
    draft.license = fill.license;
    draft.author = fill.author;
    draft.makePublic = fill.makePublic.value_or(GetUploadDraft().makePublic);
    draft.updateId = fill.updateId;
    SetUploadDraft(draft, true);
}

std::string ChameleonPlugin::UploadKey(const UploadDefaults& d) const
{
    if (!m_hosted) return {};
    // the preset too: two of the same name are two sounds, and the form may be about replacing one
    return m_hosted->Desc().id + '\n' + d.title + '\n' + d.description + (m_preset.assetId.empty() ? "" : '\n' + m_preset.assetId);
}

UploadDraft ChameleonPlugin::GetUploadDraft() const
{
    std::lock_guard<std::mutex> lock(m_uploadDraftMutex);
    return m_uploadDraft;
}

void ChameleonPlugin::SetUploadDraft(const UploadDraft& draft, bool changed)
{
    bool edit = false;
    {
        std::lock_guard<std::mutex> lock(m_uploadDraftMutex);
        if (m_uploadDraft == draft) return;
        edit = !draft.Empty() && draft.openedFor == m_uploadDraft.openedFor;
        m_uploadDraft = draft;
    }
    // A form just opened for a sound does not change the project; what is typed into it does.
    if (edit || changed) MarkDirty();
}

std::unique_ptr<UploadFormFill> ChameleonPlugin::TakeUploadFormFill() { return std::move(m_uploadFill); }

// until Idle hands the upload to CloudSession, not just while the job runs: the editor would show
// the form for the frames in between
bool ChameleonPlugin::UploadPreparing() const { return (m_previewJob && m_previewJob->Running()) || m_pendingUpload; }

bool ChameleonPlugin::UploadPreparingUpdate() const { return m_pendingUpload && !m_pendingUpload->assetId.empty(); }

void ChameleonPlugin::CancelUpload()
{
    if (m_previewJob) m_previewJob->Cancel();
    m_pendingUpload.reset();
}

void ChameleonPlugin::Idle()
{
    if (m_hosted) m_hosted->Idle();
    if (m_hosted && m_hosted->Crashed() && m_crashShown != m_hosted.get())
    {
        // the guard stopped it: the DAW goes on, the user hears silence and reads why
        m_crashShown = m_hosted.get();
        SetStatus(m_hosted->CrashReport(), true);
    }
    McpHub::Instance().Pump(); // after the synth's idle: a VST3 controller has the latest values then
    if (m_previewJob)
    {
        m_previewJob->Tick();
        if (auto r = m_previewJob->Take(); r && m_pendingUpload)
        {
            auto up = std::move(m_pendingUpload);
            if (!r->error.empty())
                m_uploadPrepareError = r->error == "cancelled" ? std::string() : "The preview could not be made: " + r->error;
            else
            {
                for (auto& one : r->renders)
                {
                    // empty when the preset made no sound on the phrase
                    if (one.spec.name == "preview") up->previewWav = std::move(one.wav);
                    // another render that failed, was silent or is too large is left out: the
                    // server takes the preset without it
                    else if (one.error.empty() && !one.wav.empty() &&
                             (m_pendingPreviewBytes <= 0 || int64_t(one.wav.size()) <= m_pendingPreviewBytes))
                        up->renders.push_back({one.spec.name, one.spec.phrase, one.spec.root, std::move(one.wav)});
                }
                Cloud().UploadPreset(std::move(*up));
            }
        }
    }
    if (m_restartFromHosted.exchange(false)) RestartHosted();
    if (m_dirtyFromHosted.exchange(false)) MarkDirty();
    if (const int changed = m_hostedParamsChanged.exchange(0))
    {
        if (changed & 2)
        {
            const auto keep = SlotMap(); // the same parameters where they still exist
            MapParams(&keep);
        }
        else
            Rescan(CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_TEXT);
    }
    TakeTouched();
    // the synth's own edits outside process (its editor while the host is stopped): ask for a flush
    if (m_hosted && m_hosted->WantsFlush()) m_hostRequests.RequestParamFlush();
    TestSwitch();
    if (!m_cloud) return;
    while (auto news = m_cloud->TakePresetNews()) FollowPreset(news->deleted, news->assetId, news->title, news->revision);
    auto load = m_cloud->TakeLoad();
    if (!load) return;

    // A downloaded preset: load its synth first unless it is the one hosted now.
    PresetInfo info;
    info.assetId = load->assetId;
    info.title = load->title;
    info.product = load->productSlug;
    info.path = load->path;
    info.revision = load->revision;
    std::vector<PluginProduct> products;
    m_cloud->Read([&](const CloudSession::View& v) { products = v.products; });
    const auto product = std::find_if(products.begin(), products.end(), [&](const PluginProduct& p) { return p.slug == info.product; });
    // A .vstpreset was saved from the VST3 build of a synth, a .clap-preset (an uploaded CLAP state)
    // from the CLAP one. Either applies to the other build too where the two keep the same state
    // (JUCE synths, state_layers.h), so the synth loads as Settings prefer; when the other build
    // does not take it, the one it was saved from loads for it.
    const host::PresetKind kind = host::PresetKindOf(info.path);
    const char* savedFrom = kind == host::PresetKind::VstPreset ? "vst3" : kind == host::PresetKind::ClapState ? "clap" : nullptr;
    const bool hostedFits = m_hosted && (product == products.end() || PluginIsProduct(m_hosted->Desc(), *product));
    std::string error;
    const QuietSwaps quiet(*this);
    if (!hostedFits && product != products.end())
    {
        const auto installed = MatchInstalled({*product}, PluginRegistry::Instance().Plugins(false));
        const host::PluginDesc* pick = installed.empty() ? nullptr : PickPlugin(installed.front(), GetSettings().preferFormat);
        if (!pick)
        {
            SetStatus(product->name + " is not installed on this computer", true);
            return;
        }
        if (!LoadHosted(*pick, error)) return;
    }
    if (ApplyPreset(info, error) || !savedFrom || !m_hosted || product == products.end()) return;
    host::Format from = host::Format::Clap;
    host::ParseFormat(savedFrom, from);
    if (m_hosted->Desc().format == from) return;
    const auto installed = MatchInstalled({*product}, PluginRegistry::Instance().Plugins(false));
    const host::PluginDesc* other = installed.empty() ? nullptr : PickPlugin(installed.front(), savedFrom);
    if (!other || other->format != from) return; // the status says why the preset did not apply
    if (LoadHosted(*other, error)) ApplyPreset(info, error);
}

// =====================================================================================
// State
// =====================================================================================

void ChameleonPlugin::MarkDirty()
{
    m_hostRequests.MarkDirty();
}

bool ChameleonPlugin::StateSave(const clap_ostream* stream)
{
    std::vector<uint8_t> bytes;
    if (m_hosted)
    {
        ChameleonState s;
        s.hasPlugin = true;
        s.plugin = m_hosted->Desc();
        s.preset = m_preset;
        s.params = SlotMap();
        s.upload = GetUploadDraft();
        s.browser = m_browser;
        s.pattern = m_pattern;
        if (!m_hosted->SaveState(s.blob)) s.blob.clear();
        bytes = SerializeChameleonState(s);
    }
    else
    {
        ChameleonState s = m_missing; // a missing plugin's state goes back as it came
        s.browser = m_browser;
        s.pattern = m_pattern;
        bytes = SerializeChameleonState(s);
    }
    size_t done = 0;
    while (done < bytes.size())
    {
        const int64_t n = stream->write(stream, bytes.data() + done, bytes.size() - done);
        if (n <= 0) return false;
        done += size_t(n);
    }
    return true;
}

bool ChameleonPlugin::StateLoad(const clap_istream* stream)
{
    std::vector<uint8_t> bytes;
    uint8_t buf[65536];
    for (;;)
    {
        const int64_t n = stream->read(stream, buf, sizeof(buf));
        if (n < 0) return false;
        if (n == 0) break;
        bytes.insert(bytes.end(), buf, buf + n);
        if (bytes.size() > (512u << 20)) return false;
    }
    ChameleonState s;
    if (!ParseChameleonState(bytes, s)) return false;

    {
        std::lock_guard<std::mutex> lock(m_uploadDraftMutex);
        m_uploadDraft = s.upload;
    }
    ++m_uploadDraftLoads;
    // not under an open window (an undo in the DAW): the user is looking through that list
    if (!m_editor)
    {
        StopPattern();
        m_browser = s.browser;
        m_pattern = s.pattern;
    }
    if (!s.hasPlugin)
    {
        UnloadHosted();
        m_missing = {};
        m_missingReason.clear();
        return true;
    }
    // The plugin as the project names it: this computer's copy from the scan if there is one,
    // else the path the project remembers.
    host::PluginDesc desc = s.plugin;
    if (auto found = PluginRegistry::Instance().Find(s.plugin.format, s.plugin.id)) desc = *found;
    const bool same = m_hosted && m_hosted->Desc().format == desc.format && m_hosted->Desc().id == desc.id;
    std::string error;
    if (!same)
    {
        std::error_code ec;
        if (desc.path.empty() || !std::filesystem::exists(std::filesystem::u8path(desc.path), ec))
            error = "it is not installed on this computer";
        else
        {
            auto next = host::LoadPlugin(desc, error);
            if (next)
            {
                WireCallbacks(*next);
                if (m_active && !next->Activate(m_sampleRate, m_minFrames, m_maxFrames))
                    error = "it could not start at this sample rate";
                else
                    Swap(std::move(next));
            }
        }
        if (!error.empty())
        {
            UnloadHosted();
            m_missing = s;
            m_missingReason = error;
            SetStatus(s.plugin.name + " is missing: " + error, true);
            return true; // the project still opens; its state stays for when the plugin is back
        }
    }
    m_missing = {};
    m_missingReason.clear();
    m_preset = s.preset;
    if (!s.blob.empty())
    {
        const std::string what = (s.preset.title.empty() ? std::string("the sound") : s.preset.title) + " (saved in the project)";
        m_hosted->NameNext(what);
        if (!m_hosted->LoadState(s.blob))
            SetStatus(desc.name + " did not take its saved state", true);
        else if (!m_hosted->LoadMessage().empty())
            SetStatus(desc.name + " on " + what + ": " + m_hosted->LoadMessage(), true);
    }
    MapParams(s.params.empty() ? nullptr : &s.params);
    if (!s.applyPresetFile.empty())
    {
        PresetInfo p = s.preset;
        p.path = s.applyPresetFile;
        if (p.title.empty()) p.title = std::filesystem::u8path(p.path).stem().u8string();
        ApplyPreset(p, error);
    }
    return true;
}

// =====================================================================================
// GUI
// =====================================================================================

namespace
{
double ToPhysical(double scale) { return EditorWindow::UsesPhysicalPixels() ? scale : 1.0; }
} // namespace

uint32_t ChameleonPlugin::BarHeight() const { return uint32_t(std::lround(EditorWindow::kBarHeight * ToPhysical(m_guiScale))); }

void ChameleonPlugin::PreferredSize(uint32_t& w, uint32_t& h) const
{
    const double k = ToPhysical(m_guiScale);
    if (m_view == View::Plugin && m_hostedWidth && m_hostedHeight)
    {
        w = std::max(m_hostedWidth, uint32_t(EditorWindow::kMinWidth * k));
        h = m_hostedHeight + BarHeight();
        return;
    }
    w = uint32_t(EditorWindow::kDefaultWidth * k);
    h = uint32_t(EditorWindow::kDefaultHeight * k);
}

void ChameleonPlugin::RequestEditorSize()
{
    uint32_t w = 0, h = 0;
    PreferredSize(w, h);
    if (w == m_guiWidth && h == m_guiHeight) return;
    if (m_hostGui && m_hostGui->request_resize && m_hostGui->request_resize(m_host, w, h))
    {
        // Most hosts call set_size from request_resize or soon after; keep the size in case they do not.
        m_guiWidth = w;
        m_guiHeight = h;
        if (m_editor) m_editor->SetSize(w, h);
    }
}

void ChameleonPlugin::LayoutEditor()
{
    if (m_editor) m_editor->Layout();
}

void ChameleonPlugin::SetView(View v)
{
    if (v == m_view) return;
    m_view = v;
    if (m_view == View::Plugin && m_hosted && !m_hosted->EditorOpen()) OpenHostedEditor();
    RequestEditorSize();
    LayoutEditor();
}

void ChameleonPlugin::OpenHostedEditor()
{
    if (!m_editor || !m_hosted || !m_editor->HostedParent() || m_hosted->EditorOpen() || !m_hosted->HasEditor()) return;
    uint32_t w = 0, h = 0;
    if (!m_hosted->OpenEditor(m_editor->HostedParent(), w, h)) return;
    m_hostedWidth = w;
    m_hostedHeight = h;
    m_hostedResizable = m_hosted->EditorResizable();
    if (m_view == View::Plugin) RequestEditorSize();
    LayoutEditor();
}

void ChameleonPlugin::CloseHostedEditor()
{
    if (m_hosted && m_hosted->EditorOpen()) m_hosted->CloseEditor();
}

void ChameleonPlugin::OnEditorWindowReady()
{
    OpenHostedEditor();
    LayoutEditor();
}

bool ChameleonPlugin::GuiCreate(const char* api, bool isFloating)
{
    if (isFloating || !api || !EditorWindow::PlatformApi() || std::strcmp(api, EditorWindow::PlatformApi()) != 0) return false;
    if (m_editor) return true;
    // Development aid (screenshots from the test host): open on the synth's own editor.
    if (const char* view = std::getenv("SCC_EDITOR_VIEW"); view && std::strcmp(view, "plugin") == 0 && m_hosted && m_hosted->HasEditor())
        m_view = View::Plugin;
    uint32_t w = 0, h = 0;
    GuiGetSize(&w, &h);
    m_editor = EditorWindow::Create(*this, w, h, m_guiScale);
    return m_editor != nullptr;
}

void ChameleonPlugin::GuiDestroy()
{
    StopPattern(); // its Stop button goes with the window
    CloseHostedEditor();
    m_editor.reset();
}

bool ChameleonPlugin::GuiSetScale(double scale)
{
    if (!EditorWindow::UsesPhysicalPixels() || scale <= 0.0) return false;
    m_guiScale = scale;
    if (m_editor) m_editor->SetScale(scale);
    return true;
}

bool ChameleonPlugin::GuiGetSize(uint32_t* width, uint32_t* height)
{
    if (m_guiWidth && m_guiHeight)
    {
        *width = m_guiWidth;
        *height = m_guiHeight;
        return true;
    }
    PreferredSize(*width, *height);
    return true;
}

bool ChameleonPlugin::GuiCanResize()
{
    // The Plugin view follows the hosted editor; a fixed-size one fixes the window too.
    return m_view == View::Browse || !m_hosted || !m_hosted->EditorOpen() || m_hostedResizable;
}

bool ChameleonPlugin::GuiAdjustSize(uint32_t* width, uint32_t* height)
{
    const double k = ToPhysical(m_guiScale);
    if (m_view == View::Plugin && m_hosted && m_hosted->EditorOpen())
    {
        if (!m_hostedResizable)
        {
            PreferredSize(*width, *height);
            return true;
        }
        uint32_t w = *width, h = *height > BarHeight() ? *height - BarHeight() : 1;
        m_hosted->ResizeEditor(w, h); // adjusts to what it can take
        *width = std::max(w, uint32_t(EditorWindow::kMinWidth * k));
        *height = h + BarHeight();
        return true;
    }
    *width = std::max(*width, uint32_t(EditorWindow::kMinWidth * k));
    *height = std::max(*height, uint32_t(EditorWindow::kMinHeight * k));
    return true;
}

bool ChameleonPlugin::GuiSetSize(uint32_t width, uint32_t height)
{
    m_guiWidth = width;
    m_guiHeight = height;
    if (m_editor) m_editor->SetSize(width, height);
    if (m_view == View::Plugin && m_hosted && m_hosted->EditorOpen() && m_hostedResizable && height > BarHeight())
    {
        uint32_t w = width, h = height - BarHeight();
        if (m_hosted->ResizeEditor(w, h))
        {
            m_hostedWidth = w;
            m_hostedHeight = h;
        }
    }
    LayoutEditor();
    return true;
}

bool ChameleonPlugin::GuiSetParent(const clap_window* window)
{
    if (!m_editor || !m_editor->SetParent(window)) return false;
    OnEditorWindowReady();
    return true;
}

bool ChameleonPlugin::GuiShow()
{
    if (!m_editor) return false;
    m_editor->Show(true);
    return true;
}

bool ChameleonPlugin::GuiHide()
{
    StopPattern();
    if (!m_editor) return false;
    m_editor->Show(false);
    return true;
}

} // namespace scc
