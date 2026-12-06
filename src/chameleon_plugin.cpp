#include "chameleon_plugin.h"

#include "cloud_session.h"
#include "editor_platform.h"
#include "editor_window.h"
#include "plugin_info.h"
#include "plugin_registry.h"
#include "product_match.h"
#include "settings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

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
const clap_plugin_latency kLatency = {ChameleonCallbacks::latency_get};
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
}

ChameleonPlugin::~ChameleonPlugin()
{
    platform::StopTimer(m_idleTimer);
    CloseHostedEditor();
    m_editor.reset();
    UnloadHosted();
    m_cloud.reset();
    if (--g_instances == 0) PluginRegistry::Instance().Shutdown();
}

bool ChameleonPlugin::Init()
{
    if (m_host && m_host->get_extension)
    {
        m_hostState = static_cast<const clap_host_state*>(m_host->get_extension(m_host, CLAP_EXT_STATE));
        m_hostLatency = static_cast<const clap_host_latency*>(m_host->get_extension(m_host, CLAP_EXT_LATENCY));
        m_hostGui = static_cast<const clap_host_gui*>(m_host->get_extension(m_host, CLAP_EXT_GUI));
    }
    ++g_instances;
    m_idleTimer = platform::StartTimer(kIdleMs, [this] { Idle(); });
    PluginRegistry::Instance().Scan(); // new and changed plugins, in the background
    return true;
}

CloudSession& ChameleonPlugin::Cloud()
{
    if (!m_cloud)
        m_cloud = std::make_unique<CloudSession>([host = m_host] {
            if (host && host->request_callback) host->request_callback(host);
        });
    return *m_cloud;
}

const void* ChameleonPlugin::GetExtension(const char* id)
{
    if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &kAudioPorts;
    if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS)) return &kNotePorts;
    if (!std::strcmp(id, CLAP_EXT_STATE)) return &kState;
    if (!std::strcmp(id, CLAP_EXT_LATENCY)) return &kLatency;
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
        if (m_hostLatency) m_hostLatency->changed(m_host);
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

void ReadTransport(const clap_event_transport* t, host::Transport& out)
{
    out.valid = true;
    out.playing = (t->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
    out.recording = (t->flags & CLAP_TRANSPORT_IS_RECORDING) != 0;
    if (t->flags & CLAP_TRANSPORT_HAS_TEMPO) out.tempo = t->tempo;
    if (t->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE)
    {
        out.songPosBeats = double(t->song_pos_beats) / double(CLAP_BEATTIME_FACTOR);
        out.barStartBeats = double(t->bar_start) / double(CLAP_BEATTIME_FACTOR);
        out.loopStartBeats = double(t->loop_start_beats) / double(CLAP_BEATTIME_FACTOR);
        out.loopEndBeats = double(t->loop_end_beats) / double(CLAP_BEATTIME_FACTOR);
    }
    if (t->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE)
    {
        out.timeSigNum = t->tsig_num;
        out.timeSigDenom = t->tsig_denom;
    }
    out.looping = (t->flags & CLAP_TRANSPORT_IS_LOOP_ACTIVE) != 0;
}
} // namespace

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
    std::stable_sort(m_events.begin(), m_events.end(), [](const host::MidiEvent& a, const host::MidiEvent& b) { return a.time < b.time; });
    block.events = m_events.data();
    block.eventCount = uint32_t(m_events.size());

    if (pr->transport)
    {
        ReadTransport(pr->transport, block.transport);
        if (pr->transport->flags & CLAP_TRANSPORT_HAS_SECONDS_TIMELINE)
            m_samplePos = int64_t(double(pr->transport->song_pos_seconds) / double(CLAP_SECTIME_FACTOR) * m_sampleRate);
    }
    block.transport.samplePos = m_samplePos;
    m_samplePos += frames;

    m_live->Process(block);
    if (pr->audio_outputs_count > 0) pr->audio_outputs[0].constant_mask = 0;
    return CLAP_PROCESS_CONTINUE;
}

// =====================================================================================
// Hosting
// =====================================================================================

void ChameleonPlugin::WireCallbacks(host::HostedPlugin& p)
{
    p.onStateDirty = [this] { m_dirtyFromHosted = true; };
    p.onRestartRequested = [this] { m_restartFromHosted = true; };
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
    SetStatus("Loaded " + desc.name + " (" + (desc.format == host::Format::Clap ? "CLAP" : "VST3") + ")", false);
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
    }
    if (old)
    {
        if (old->IsActive()) old->Deactivate();
        old.reset();
    }
    m_hostedWidth = m_hostedHeight = 0;
    if (m_editor) OpenHostedEditor();
    CheckLatency();
}

void ChameleonPlugin::CheckLatency()
{
    if (!m_active) return;
    const uint32_t now = m_hosted && m_hosted->IsActive() ? m_hosted->Latency() : 0;
    if (now != m_reportedLatency && m_host && m_host->request_restart) m_host->request_restart(m_host);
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
    if (!m_hosted->LoadPresetFile(preset.path, error))
    {
        SetStatus("Cannot apply " + preset.title + ": " + error, true);
        return false;
    }
    m_preset = preset;
    SetStatus(preset.title + " applied", false);
    MarkDirty();
    return true;
}

void ChameleonPlugin::Idle()
{
    if (m_hosted) m_hosted->Idle();
    if (m_restartFromHosted.exchange(false)) RestartHosted();
    if (m_dirtyFromHosted.exchange(false)) MarkDirty();
    if (!m_cloud) return;
    auto load = m_cloud->TakeLoad();
    if (!load) return;

    // A downloaded preset: load its synth first unless it is the one hosted now.
    PresetInfo info;
    info.assetId = load->assetId;
    info.title = load->title;
    info.product = load->productSlug;
    info.path = load->path;
    std::vector<PluginProduct> products;
    m_cloud->Read([&](const CloudSession::View& v) { products = v.products; });
    const auto product = std::find_if(products.begin(), products.end(), [&](const PluginProduct& p) { return p.slug == info.product; });
    const bool hostedFits = m_hosted && (product == products.end() || PluginIsProduct(m_hosted->Desc(), *product));
    std::string error;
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
    ApplyPreset(info, error);
}

// =====================================================================================
// State
// =====================================================================================

void ChameleonPlugin::MarkDirty()
{
    if (m_hostState) m_hostState->mark_dirty(m_host);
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
        if (!m_hosted->SaveState(s.blob)) s.blob.clear();
        bytes = SerializeChameleonState(s);
    }
    else
        bytes = SerializeChameleonState(m_missing); // a missing plugin's state goes back as it came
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
    if (!s.blob.empty() && !m_hosted->LoadState(s.blob)) SetStatus(desc.name + " did not take its saved state", true);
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
    if (!m_editor) return false;
    m_editor->Show(false);
    return true;
}

} // namespace scc
