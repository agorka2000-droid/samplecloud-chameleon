// A CLAP instrument for the crash-guard tests: a quiet 220 Hz tone that crashes (or throws) where
// SCC_CRASHY says: create, init, activate, process, state, or throw-<one of these>. Unset: it works.
// touch-all: it sends a gesture for each of its 300 parameters after two seconds of sound, as some
// synths do for a preset they load; touch-one: for the last one only, as a knob turned in its editor.
// slow-preset: four times as loud until a state is in it, which takes it 0.4 s.
// log-notes: prints every note and MIDI message it gets, with the time in seconds.
// needs-transport: silent unless the transport plays with every timeline, all at one place and moving.

#include <clap/clap.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
std::string Mode()
{
    const char* m = std::getenv("SCC_CRASHY");
    return m ? m : "";
}

void Break(const char* where)
{
    const std::string mode = Mode();
    if (mode == where)
    {
        volatile int* p = nullptr;
        *p = 42; // an access violation, as a broken plugin makes it
    }
    if (mode == std::string("throw-") + where) throw std::runtime_error(std::string("crashy: ") + where);
}

struct Crashy
{
    clap_plugin plugin{};
    double rate = 48000.0;
    double phase = 0.0;
    int blocks = 0;
    uint64_t frames = 0;
    bool touched = false;
    std::atomic<bool> hasState{false};
    double lastSeconds = -1.0;
};

Crashy* Self(const clap_plugin* p) { return static_cast<Crashy*>(p->plugin_data); }

const char* const kFeatures[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_SYNTHESIZER, nullptr};
const clap_plugin_descriptor kDesc = {
    CLAP_VERSION_INIT, "cloud.sample.test.crashy", "Crashy (test)", "sample.cloud", "", "", "", "1.0.0",
    "A plugin that crashes on purpose, for Chameleon's tests", kFeatures};

uint32_t AudioCount(const clap_plugin*, bool isInput) { return isInput ? 0 : 1; }
bool AudioGet(const clap_plugin*, uint32_t index, bool isInput, clap_audio_port_info* info)
{
    if (isInput || index != 0) return false;
    info->id = 0;
    std::strcpy(info->name, "Out");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = 2;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}
const clap_plugin_audio_ports kAudioPorts = {AudioCount, AudioGet};

uint32_t NoteCount(const clap_plugin*, bool isInput) { return isInput ? 1 : 0; }
bool NoteGet(const clap_plugin*, uint32_t index, bool isInput, clap_note_port_info* info)
{
    if (!isInput || index != 0) return false;
    info->id = 0;
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    std::strcpy(info->name, "Notes");
    return true;
}
const clap_plugin_note_ports kNotePorts = {NoteCount, NoteGet};

bool StateSave(const clap_plugin*, const clap_ostream* out)
{
    static const char kBlob[] = "crashy";
    return out->write(out, kBlob, sizeof(kBlob)) == sizeof(kBlob);
}
bool StateLoad(const clap_plugin* p, const clap_istream* in)
{
    Break("state");
    if (Mode() == "slow-preset") std::this_thread::sleep_for(std::chrono::milliseconds(400));
    Self(p)->hasState = true;
    if (Mode() == "log-notes") std::printf("%.4f preset\n", double(Self(p)->frames) / Self(p)->rate);
    char buf[64];
    while (in->read(in, buf, sizeof(buf)) > 0)
    {
    }
    return true;
}
const clap_plugin_state kState = {StateSave, StateLoad};

bool GoodTransport(Crashy& s, const clap_event_transport* t)
{
    constexpr uint32_t kAll = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_SECONDS_TIMELINE |
                              CLAP_TRANSPORT_HAS_TIME_SIGNATURE | CLAP_TRANSPORT_IS_PLAYING;
    if (!t || (t->flags & kAll) != kAll) return false;
    const double beats = double(t->song_pos_beats) / double(CLAP_BEATTIME_FACTOR);
    const double seconds = double(t->song_pos_seconds) / double(CLAP_SECTIME_FACTOR);
    const bool moved = seconds > s.lastSeconds || seconds == 0.0;
    s.lastSeconds = seconds;
    const double bar = double(t->bar_start) / double(CLAP_BEATTIME_FACTOR);
    return moved && std::fabs(beats - seconds * t->tempo / 60.0) < 0.001 && beats >= bar - 0.001 && beats < bar + 4.001;
}

void LogNotes(const Crashy& s, const clap_input_events* in)
{
    for (uint32_t i = 0, n = in ? in->size(in) : 0; i < n; ++i)
    {
        const clap_event_header* h = in->get(in, i);
        const double at = (double(s.frames) + h->time) / s.rate;
        if (h->type == CLAP_EVENT_MIDI)
        {
            const auto* m = reinterpret_cast<const clap_event_midi*>(h);
            std::printf("%.4f midi %02x %d %d\n", at, m->data[0], m->data[1], m->data[2]);
        }
        else if (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF)
        {
            const auto* e = reinterpret_cast<const clap_event_note*>(h);
            std::printf("%.4f %s %d\n", at, h->type == CLAP_EVENT_NOTE_ON ? "on" : "off", e->key);
        }
        else if (h->type == CLAP_EVENT_NOTE_CHOKE || h->type == CLAP_EVENT_NOTE_EXPRESSION)
            std::printf("%.4f other %d\n", at, h->type);
    }
}

constexpr uint32_t kParamCount = 300;
const clap_plugin_params kParams = {
    [](const clap_plugin*) -> uint32_t { return kParamCount; },
    [](const clap_plugin*, uint32_t index, clap_param_info* info) {
        if (index >= kParamCount) return false;
        *info = {};
        info->id = index;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
        info->max_value = 1.0;
        std::snprintf(info->name, sizeof(info->name), "Knob %u", index + 1);
        return true;
    },
    [](const clap_plugin*, clap_id id, double* value) {
        *value = 0.0;
        return id < kParamCount;
    },
    [](const clap_plugin*, clap_id, double value, char* out, uint32_t size) {
        std::snprintf(out, size, "%.2f", value);
        return true;
    },
    [](const clap_plugin*, clap_id, const char* text, double* value) {
        *value = std::atof(text);
        return true;
    },
    [](const clap_plugin*, const clap_input_events*, const clap_output_events*) {}};

void Touch(const clap_output_events* out, clap_id id)
{
    for (const uint16_t type : {uint16_t(CLAP_EVENT_PARAM_GESTURE_BEGIN), uint16_t(CLAP_EVENT_PARAM_GESTURE_END)})
    {
        clap_event_param_gesture e{};
        e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, type, 0};
        e.param_id = id;
        out->try_push(out, &e.header);
    }
}

// an editor with nothing in it: enough for Chameleon to have it open
const clap_plugin_gui kGui = {
    [](const clap_plugin*, const char*, bool floating) { return !floating; },
    [](const clap_plugin*, const char**, bool*) { return false; },
    [](const clap_plugin*, const char*, bool) { return true; },
    [](const clap_plugin*) {},
    [](const clap_plugin*, double) { return true; },
    [](const clap_plugin*, uint32_t* w, uint32_t* h) {
        *w = 400;
        *h = 300;
        return true;
    },
    [](const clap_plugin*) { return false; },
    [](const clap_plugin*, clap_gui_resize_hints*) { return false; },
    [](const clap_plugin*, uint32_t*, uint32_t*) { return false; },
    [](const clap_plugin*, uint32_t, uint32_t) { return false; },
    [](const clap_plugin*, const clap_window*) { return true; },
    [](const clap_plugin*, const clap_window*) { return false; },
    [](const clap_plugin*, const char*) {},
    [](const clap_plugin*) { return true; },
    [](const clap_plugin*) { return true; }};

const clap_plugin* Create(const clap_host* host)
{
    (void)host;
    Break("create");
    auto* self = new Crashy;
    self->plugin.desc = &kDesc;
    self->plugin.plugin_data = self;
    self->plugin.init = [](const clap_plugin*) {
        Break("init");
        return true;
    };
    self->plugin.destroy = [](const clap_plugin* p) { delete Self(p); };
    self->plugin.activate = [](const clap_plugin* p, double rate, uint32_t, uint32_t) {
        Break("activate");
        Self(p)->rate = rate;
        return true;
    };
    self->plugin.deactivate = [](const clap_plugin*) {};
    self->plugin.start_processing = [](const clap_plugin*) { return true; };
    self->plugin.stop_processing = [](const clap_plugin*) {};
    self->plugin.reset = [](const clap_plugin*) {};
    self->plugin.process = [](const clap_plugin* p, const clap_process* pr) -> clap_process_status {
        Crashy* s = Self(p);
        if (++s->blocks == 20) Break("process"); // after a little sound
        if (Mode() == "log-notes") LogNotes(*s, pr->in_events), std::fflush(stdout);
        s->frames += pr->frames_count;
        if (!s->touched && double(s->frames) > 2.0 * s->rate)
        {
            s->touched = true;
            const std::string mode = Mode();
            if (mode == "touch-one") Touch(pr->out_events, kParamCount - 1);
            for (clap_id id = 0; mode == "touch-all" && id < kParamCount; ++id) Touch(pr->out_events, id);
        }
        if (pr->audio_outputs_count < 1) return CLAP_PROCESS_CONTINUE;
        float** out = pr->audio_outputs[0].data32;
        const float loud = Mode() == "slow-preset" && !s->hasState ? 4.0f : 1.0f;
        const float gain = loud * (Mode() == "needs-transport" && !GoodTransport(*s, pr->transport) ? 0.0f : 0.25f);
        for (uint32_t i = 0; i < pr->frames_count; ++i)
        {
            const float v = gain * float(std::sin(s->phase));
            s->phase += 2.0 * 3.14159265358979 * 220.0 / s->rate;
            if (s->phase > 2.0 * 3.14159265358979) s->phase -= 2.0 * 3.14159265358979;
            for (uint32_t c = 0; c < pr->audio_outputs[0].channel_count; ++c) out[c][i] = v;
        }
        return CLAP_PROCESS_CONTINUE;
    };
    self->plugin.get_extension = [](const clap_plugin*, const char* id) -> const void* {
        if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &kAudioPorts;
        if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS)) return &kNotePorts;
        if (!std::strcmp(id, CLAP_EXT_STATE)) return &kState;
        if (!std::strcmp(id, CLAP_EXT_PARAMS)) return &kParams;
        if (!std::strcmp(id, CLAP_EXT_GUI)) return &kGui;
        return nullptr;
    };
    self->plugin.on_main_thread = [](const clap_plugin*) {};
    return &self->plugin;
}

const clap_plugin_factory kFactory = {
    [](const clap_plugin_factory*) -> uint32_t { return 1; },
    [](const clap_plugin_factory*, uint32_t index) -> const clap_plugin_descriptor* { return index == 0 ? &kDesc : nullptr; },
    [](const clap_plugin_factory*, const clap_host* host, const char* id) -> const clap_plugin* {
        return std::strcmp(id, kDesc.id) ? nullptr : Create(host);
    }};
} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry clap_entry = {
    CLAP_VERSION_INIT, [](const char*) { return true; }, [] {},
    [](const char* id) -> const void* { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? nullptr : &kFactory; }};
