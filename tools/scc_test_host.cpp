// scc-test-host: a small CLAP host for testing SampleCloud Chameleon without a DAW.
//
// It loads the Chameleon .clap, gives it a project state (a hosted plugin and a preset file to
// apply, or a state saved before), plays a chord and writes a WAV, and can save the state again.
// --gui shows the editor for a while (SCC_EDITOR_SCREENSHOT=file.bmp saves a frame of it).
// --gui-audio processes audio meanwhile, as a DAW with its transport running or not does.
// --transport <letters> plays at 120 BPM as a DAW that gives only: t tempo, b beats, s seconds,
// m time signature, with --out; p: playing.
// --params lists Chameleon's parameters (the slots mapped to the synth's); --set-param sends one
// slot a value with the first notes and reads it back after the render, through the synth.
// --serve keeps the instance running (audio blocks in real time, the main thread pumped) for a
// while: with SCC_MCP_PORT and SCC_MCP_TOKEN set, an MCP client can drive it meanwhile.
// --audio-thread plays the blocks on a thread of their own, as a DAW does; the peak of it all is printed.
// --serve-wav records it, holding A3 (220 Hz) all along: a pitch check for what the client does.
//
//   scc-test-host <Chameleon.clap> [--plugin <clap|vst3> <id> <module path>] [--preset <file>]
//                 [--load <state file>] [--save <state file>] [--out <wav>] [--seconds <s>]
//                 [--gui <seconds>] [--gui-audio] [--gui-scale <factor>] [--window-shot <bmp>] [--rate <hz>] [--block <frames>]
//                 [--params] [--set-param <slot> <0..1>] [--serve <seconds>] [--audio-thread] [--serve-wav <wav>]
//
// Exit code 0 when the render is not silent (or with no --out), 1 when it is, 2 on errors.

#include "chameleon_state.h"

#include <clap/clap.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;

namespace
{

std::vector<std::string> Args(int argc, char** argv)
{
    std::vector<std::string> out;
#ifdef _WIN32
    int n = 0;
    wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n);
    for (int i = 0; i < n; ++i) out.push_back(fs::path(w[i]).u8string());
    LocalFree(w);
#else
    for (int i = 0; i < argc; ++i) out.push_back(argv[i]);
#endif
    return out;
}

// ---- host ----
std::atomic<bool> g_callback{false};
std::atomic<bool> g_restart{false};
uint32_t g_guiW = 0, g_guiH = 0;
bool g_resizeRequested = false;

const clap_host_latency kHostLatency = {[](const clap_host*) {}};
const clap_host_state kHostState = {[](const clap_host*) {}};
const clap_host_gui kHostGui = {
    [](const clap_host*) {},
    [](const clap_host*, uint32_t w, uint32_t h) {
        g_guiW = w;
        g_guiH = h;
        g_resizeRequested = true;
        return true;
    },
    [](const clap_host*) { return false; },
    [](const clap_host*) { return false; },
    [](const clap_host*, bool) {},
};
std::atomic<int> g_rescans{0};
std::atomic<int> g_flushRequests{0};
const clap_host_params kHostParams = {[](const clap_host*, clap_param_rescan_flags) { ++g_rescans; },
                                      [](const clap_host*, clap_id, clap_param_clear_flags) {},
                                      [](const clap_host*) { ++g_flushRequests; }};
const clap_host_log kHostLog = {[](const clap_host*, clap_log_severity s, const char* msg) { std::fprintf(stderr, "[log %d] %s\n", int(s), msg); }};

const void* HostGetExtension(const clap_host*, const char* id)
{
    if (!std::strcmp(id, CLAP_EXT_LATENCY)) return &kHostLatency;
    if (!std::strcmp(id, CLAP_EXT_STATE)) return &kHostState;
    if (!std::strcmp(id, CLAP_EXT_GUI)) return &kHostGui;
    if (!std::strcmp(id, CLAP_EXT_LOG)) return &kHostLog;
    if (!std::strcmp(id, CLAP_EXT_PARAMS)) return &kHostParams;
    return nullptr;
}

clap_host MakeHost()
{
    clap_host h{};
    h.clap_version = CLAP_VERSION;
    h.name = "scc-test-host";
    h.vendor = "sample.cloud";
    h.url = "";
    h.version = "1";
    h.get_extension = HostGetExtension;
    h.request_restart = [](const clap_host*) { g_restart = true; };
    h.request_process = [](const clap_host*) {};
    h.request_callback = [](const clap_host*) { g_callback = true; };
    return h;
}

// ---- streams ----
struct OutStream
{
    std::vector<uint8_t> data;
    clap_ostream s{this, [](const clap_ostream* st, const void* buf, uint64_t size) -> int64_t {
                       auto* self = static_cast<OutStream*>(st->ctx);
                       const auto* b = static_cast<const uint8_t*>(buf);
                       self->data.insert(self->data.end(), b, b + size);
                       return int64_t(size);
                   }};
};

struct InStream
{
    const std::vector<uint8_t>& data;
    size_t pos = 0;
    clap_istream s{this, [](const clap_istream* st, void* buf, uint64_t size) -> int64_t {
                       auto* self = static_cast<InStream*>(st->ctx);
                       const size_t n = std::min<size_t>(size_t(size), self->data.size() - self->pos);
                       std::memcpy(buf, self->data.data() + self->pos, n);
                       self->pos += n;
                       return int64_t(n);
                   }};
    explicit InStream(const std::vector<uint8_t>& d) : data(d) {}
};

// ---- events ----
struct Events
{
    std::vector<clap_event_note> notes;
    std::vector<clap_event_param_value> params; ///< after the notes, all at time 0
    clap_input_events in{this,
                         [](const clap_input_events* l) {
                             auto* self = static_cast<const Events*>(l->ctx);
                             return uint32_t(self->notes.size() + self->params.size());
                         },
                         [](const clap_input_events* l, uint32_t i) -> const clap_event_header* {
                             auto* self = static_cast<const Events*>(l->ctx);
                             if (i < self->notes.size()) return &self->notes[i].header;
                             return &self->params[i - self->notes.size()].header;
                         }};
};

clap_event_param_value ParamValue(clap_id id, double value)
{
    clap_event_param_value e{};
    e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
    e.param_id = id;
    e.note_id = -1;
    e.port_index = -1;
    e.channel = -1;
    e.key = -1;
    e.value = value;
    return e;
}

/// Chameleon's parameters: how many slots are mapped, the first ones, and the given one.
void ListParams(const clap_plugin* plugin, const clap_plugin_params* params, int show)
{
    const uint32_t n = params->count(plugin);
    int mapped = 0;
    for (uint32_t i = 0; i < n; ++i)
    {
        clap_param_info info{};
        params->get_info(plugin, i, &info);
        const bool free = std::strncmp(info.name, "Unassigned", 10) == 0;
        if (!free) ++mapped;
        if (int(i) < show)
        {
            double v = 0;
            params->get_value(plugin, info.id, &v);
            char text[128] = {};
            params->value_to_text(plugin, info.id, v, text, sizeof(text));
            std::printf("  param %u \"%s\" = %.4f (%s)\n", info.id, info.name, v, text);
        }
    }
    std::printf("params: %u slots, %d mapped\n", n, mapped);
}

clap_event_note Note(uint16_t type, int key, double velocity)
{
    clap_event_note n{};
    n.header.size = sizeof(n);
    n.header.time = 0;
    n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    n.header.type = type;
    n.note_id = -1;
    n.port_index = 0;
    n.channel = 0;
    n.key = int16_t(key);
    n.velocity = velocity;
    return n;
}

const clap_output_events kNoOutput = {nullptr, [](const clap_output_events*, const clap_event_header*) { return true; }};

void PumpMessages(const clap_plugin* plugin)
{
#ifdef _WIN32
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
#endif
    if (g_callback.exchange(false)) plugin->on_main_thread(plugin);
}

void PumpFor(const clap_plugin* plugin, double seconds)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < until)
    {
        PumpMessages(plugin);
#ifdef _WIN32
        Sleep(5);
#endif
    }
}

bool WriteWav(const std::string& path, const std::vector<float>& interleaved, int rate)
{
    std::ofstream f(fs::u8path(path), std::ios::binary);
    if (!f) return false;
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    const uint32_t bytes = uint32_t(interleaved.size() * sizeof(float));
    f.write("RIFF", 4);
    u32(36 + bytes);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(3); // IEEE float
    u16(2);
    u32(uint32_t(rate));
    u32(uint32_t(rate) * 8);
    u16(8);
    u16(32);
    f.write("data", 4);
    u32(bytes);
    f.write(reinterpret_cast<const char*>(interleaved.data()), std::streamsize(bytes));
    return bool(f);
}

std::vector<uint8_t> ReadAll(const std::string& path)
{
    std::ifstream f(fs::u8path(path), std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

#ifdef _WIN32
HWND MakeWindow(uint32_t w, uint32_t h)
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SccTestHost";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassW(&wc);
    RECT rc{0, 0, LONG(w), LONG(h)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    return CreateWindowW(L"SccTestHost", L"scc-test-host", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, rc.right - rc.left, rc.bottom - rc.top, nullptr,
                         nullptr, wc.hInstance, nullptr);
}

/// Saves the window's client area as a 24-bit BMP (PrintWindow: also child windows of other modules).
void SaveWindowShot(HWND hwnd, const std::string& path)
{
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right, h = rc.bottom;
    HDC screen = GetDC(hwnd);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    PrintWindow(hwnd, mem, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = h;
    bi.biPlanes = 1;
    bi.biBitCount = 24;
    bi.biCompression = BI_RGB;
    const int stride = (w * 3 + 3) & ~3;
    std::vector<char> pixels(size_t(stride) * size_t(h));
    GetDIBits(mem, bmp, 0, UINT(h), pixels.data(), reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(hwnd, screen);
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(bi);
    fh.bfSize = DWORD(fh.bfOffBits + pixels.size());
    std::ofstream f(fs::u8path(path), std::ios::binary);
    f.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    f.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
    f.write(pixels.data(), std::streamsize(pixels.size()));
}

void FitWindow(HWND hwnd, uint32_t w, uint32_t h)
{
    RECT rc{0, 0, LONG(w), LONG(h)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    SetWindowPos(hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
}
#endif


/// The transport of a DAW at 120 BPM that gives only what letters say (--transport), sec from the song's start.
clap_event_transport FakeTransport(const std::string& transport, double sec)
{
    clap_event_transport tr{};
    tr.header = {sizeof(tr), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT, 0};
    auto has = [&](char c, uint32_t flag) {
        if (transport.find(c) == std::string::npos) return false;
        tr.flags |= flag;
        return true;
    };
    has('p', CLAP_TRANSPORT_IS_PLAYING);
    if (has('t', CLAP_TRANSPORT_HAS_TEMPO)) tr.tempo = 120.0;
    if (has('b', CLAP_TRANSPORT_HAS_BEATS_TIMELINE)) tr.song_pos_beats = clap_beattime(sec * 2.0 * double(CLAP_BEATTIME_FACTOR));
    if (has('s', CLAP_TRANSPORT_HAS_SECONDS_TIMELINE)) tr.song_pos_seconds = clap_sectime(sec * double(CLAP_SECTIME_FACTOR));
    if (has('m', CLAP_TRANSPORT_HAS_TIME_SIGNATURE)) tr.tsig_num = tr.tsig_denom = 4;
    return tr;
}
} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const auto args = Args(argc, argv);
    if (args.size() < 2)
    {
        std::fprintf(stderr, "usage: scc-test-host <Chameleon.clap> [--plugin <clap|vst3> <id> <path>] [--preset f] [--load f] [--save f] "
                             "[--out wav] [--seconds s] [--gui s] [--rate hz] [--block n]\n");
        return 2;
    }
    std::string pluginFormat, pluginId, pluginPath, preset, loadFile, saveFile, outFile, windowShot, serveWav, transport;
    bool listParams = false, guiAudio = false, audioThread = false;
    int setSlot = -1;
    double setValue = 0.0;
    double seconds = 3.0, guiSeconds = 0.0, serveSeconds = 0.0, guiScale = 1.0;
    int rate = 48000;
    uint32_t block = 256;
    for (size_t i = 2; i < args.size(); ++i)
    {
        const std::string& a = args[i];
        auto next = [&]() -> std::string { return i + 1 < args.size() ? args[++i] : std::string(); };
        if (a == "--plugin")
        {
            pluginFormat = next();
            pluginId = next();
            pluginPath = next();
        }
        else if (a == "--preset") preset = next();
        else if (a == "--load") loadFile = next();
        else if (a == "--save") saveFile = next();
        else if (a == "--out") outFile = next();
        else if (a == "--seconds") seconds = std::atof(next().c_str());
        else if (a == "--gui") guiSeconds = std::atof(next().c_str());
        else if (a == "--gui-scale") guiScale = std::atof(next().c_str()); // 2: a sharp picture for the web
        else if (a == "--transport") transport = next();
        else if (a == "--gui-audio") guiAudio = true;
        else if (a == "--window-shot") windowShot = next();
        else if (a == "--rate") rate = std::atoi(next().c_str());
        else if (a == "--block") block = uint32_t(std::atoi(next().c_str()));
        else if (a == "--params") listParams = true;
        else if (a == "--serve") serveSeconds = std::atof(next().c_str());
        else if (a == "--audio-thread") audioThread = true;
        else if (a == "--serve-wav") serveWav = next();
        else if (a == "--set-param")
        {
            setSlot = std::atoi(next().c_str());
            setValue = std::atof(next().c_str());
        }
        else
        {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            return 2;
        }
    }

#ifdef _WIN32
    OleInitialize(nullptr); // plugins' editors (drag and drop) expect it on the UI thread
    HMODULE lib = LoadLibraryExW(fs::absolute(fs::u8path(args[1])).wstring().c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!lib)
    {
        std::fprintf(stderr, "cannot load %s\n", args[1].c_str());
        return 2;
    }
    auto* entry = reinterpret_cast<const clap_plugin_entry*>(GetProcAddress(lib, "clap_entry"));
#endif
    if (!entry || !entry->init(args[1].c_str()))
    {
        std::fprintf(stderr, "no clap_entry\n");
        return 2;
    }
    auto* factory = static_cast<const clap_plugin_factory*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    const clap_plugin_descriptor* desc = factory ? factory->get_plugin_descriptor(factory, 0) : nullptr;
    if (!desc)
    {
        std::fprintf(stderr, "no plugin in the factory\n");
        return 2;
    }
    clap_host host = MakeHost();
    const clap_plugin* plugin = factory->create_plugin(factory, &host, desc->id);
    if (!plugin || !plugin->init(plugin))
    {
        std::fprintf(stderr, "cannot create %s\n", desc->id);
        return 2;
    }
    std::printf("loaded %s %s\n", desc->name, desc->version);
    auto* state = static_cast<const clap_plugin_state*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
    auto* gui = static_cast<const clap_plugin_gui*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
    auto* params = static_cast<const clap_plugin_params*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));

    // the project state to start from
    std::vector<uint8_t> startState;
    if (!loadFile.empty())
        startState = ReadAll(loadFile);
    else if (!pluginId.empty())
    {
        scc::ChameleonState s;
        s.hasPlugin = scc::host::ParseFormat(pluginFormat, s.plugin.format);
        s.plugin.id = pluginId;
        s.plugin.path = pluginPath;
        s.plugin.name = fs::u8path(pluginPath).stem().u8string();
        s.applyPresetFile = preset;
        startState = scc::SerializeChameleonState(s);
    }
    if (!startState.empty())
    {
        InStream in(startState);
        const auto t0 = std::chrono::steady_clock::now();
        if (!state->load(plugin, &in.s))
        {
            std::fprintf(stderr, "the plugin refused the state\n");
            return 2;
        }
        std::printf("state loaded (%zu bytes) in %.0f ms\n", startState.size(),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    if (listParams || setSlot >= 0)
    {
        if (!params)
        {
            std::fprintf(stderr, "no params extension\n");
            return 2;
        }
        std::printf("rescans so far: %d\n", g_rescans.load());
        ListParams(plugin, params, listParams ? 5 : 0);
    }

    if (serveSeconds > 0)
    {
        if (!plugin->activate(plugin, double(rate), 1, block))
        {
            std::fprintf(stderr, "activate failed\n");
            return 2;
        }
        plugin->start_processing(plugin);
        std::vector<float> left(block), right(block);
        float* chans[2] = {left.data(), right.data()};
        clap_audio_buffer outBuf{};
        outBuf.data32 = chans;
        outBuf.channel_count = 2;
        Events events;
        clap_process pr{};
        pr.frames_count = block;
        pr.audio_outputs = &outBuf;
        pr.audio_outputs_count = 1;
        pr.in_events = &events.in;
        pr.out_events = &kNoOutput;
        std::printf("serving for %.0f s\n", serveSeconds);
        std::vector<float> served;
        bool held = false;
        const auto start = std::chrono::steady_clock::now();
        uint64_t done = 0;
        float peak = 0.0f, last = 0.0f; // of everything, and of the last block
        // audio in real time, the main thread in between or meanwhile
        auto play = [&] {
            const double due = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() * rate;
            while (double(done) < due)
            {
                events.notes.clear();
                events.params.clear();
                // the held note: again whenever a client loaded another synth or preset under it
                if (!serveWav.empty() && (!held || done % (uint64_t(rate) * 2) < block))
                {
                    if (held) events.notes.push_back(Note(CLAP_EVENT_NOTE_OFF, 57, 0.0));
                    events.notes.push_back(Note(CLAP_EVENT_NOTE_ON, 57, 0.8));
                    held = true;
                }
                plugin->process(plugin, &pr);
                last = 0.0f;
                for (const float x : left) last = std::max(last, std::fabs(x));
                peak = std::max(peak, last);
                pr.steady_time += block;
                done += block;
                if (!serveWav.empty())
                    for (uint32_t i = 0; i < block; ++i)
                    {
                        served.push_back(left[i]);
                        served.push_back(right[i]);
                    }
            }
        };
        auto running = [&] { return std::chrono::steady_clock::now() - start < std::chrono::duration<double>(serveSeconds); };
        std::thread audio;
        if (audioThread)
            audio = std::thread([&] {
                while (running())
                {
                    play();
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            });
        while (running())
        {
            if (!audioThread) play();
            PumpMessages(plugin);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (audio.joinable()) audio.join();
        std::printf("served: peak %.2f, at the end %.2f\n", peak, last);
        plugin->stop_processing(plugin);
        plugin->deactivate(plugin);
        if (!serveWav.empty() && !WriteWav(serveWav, served, rate)) std::fprintf(stderr, "cannot write %s\n", serveWav.c_str());
    }

    int code = 0;
    if (!outFile.empty())
    {
        if (!plugin->activate(plugin, double(rate), 1, block))
        {
            std::fprintf(stderr, "activate failed\n");
            return 2;
        }
        plugin->start_processing(plugin);
        std::vector<float> left(block), right(block);
        float* chans[2] = {left.data(), right.data()};
        clap_audio_buffer outBuf{};
        outBuf.data32 = chans;
        outBuf.channel_count = 2;
        Events events;
        clap_process pr{};
        pr.frames_count = block;
        pr.audio_outputs = &outBuf;
        pr.audio_outputs_count = 1;
        pr.in_events = &events.in;
        pr.out_events = &kNoOutput;
        pr.steady_time = 0;

        const int keys[] = {48, 60, 63, 67};
        const uint64_t total = uint64_t(seconds * rate);
        const uint64_t offAt = uint64_t(total * 0.6);
        std::vector<float> wav;
        wav.reserve(size_t(total) * 2);
        // a short warm-up: some synths settle their parameters in the first blocks
        for (int i = 0; i < 20; ++i)
        {
            events.notes.clear();
            plugin->process(plugin, &pr);
            PumpMessages(plugin);
        }
        bool on = false, off = false;
        for (uint64_t pos = 0; pos < total; pos += block)
        {
            events.notes.clear();
            events.params.clear();
            if (!on)
            {
                for (int k : keys) events.notes.push_back(Note(CLAP_EVENT_NOTE_ON, k, 0.8));
                if (setSlot >= 0) events.params.push_back(ParamValue(clap_id(setSlot), setValue));
                on = true;
            }
            else if (!off && pos >= offAt)
            {
                for (int k : keys) events.notes.push_back(Note(CLAP_EVENT_NOTE_OFF, k, 0.0));
                off = true;
            }
            const clap_event_transport tr = FakeTransport(transport, double(pos) / rate);
            pr.transport = transport.empty() ? nullptr : &tr;
            plugin->process(plugin, &pr);
            pr.steady_time += block;
            for (uint32_t i = 0; i < block && pos + i < total; ++i)
            {
                wav.push_back(left[i]);
                wav.push_back(right[i]);
            }
            PumpMessages(plugin);
        }
        plugin->stop_processing(plugin);
        double peak = 0.0, sum = 0.0;
        for (float x : wav)
        {
            peak = std::max(peak, double(std::fabs(x)));
            sum += double(x) * double(x);
        }
        const double rms = wav.empty() ? 0.0 : std::sqrt(sum / double(wav.size()));
        auto db = [](double v) { return v > 0 ? 20.0 * std::log10(v) : -200.0; };
        std::printf("rendered %.1f s: peak %.1f dBFS, rms %.1f dBFS\n", seconds, db(peak), db(rms));
        if (!WriteWav(outFile, wav, rate)) std::fprintf(stderr, "cannot write %s\n", outFile.c_str());
        code = peak > 1e-4 ? 0 : 1;
        plugin->deactivate(plugin);
        if (setSlot >= 0 && params)
        {
            PumpFor(plugin, 0.1); // a VST3 synth's editor side takes the value on the main thread
            double v = -1;
            params->get_value(plugin, clap_id(setSlot), &v);
            char text[128] = {};
            params->value_to_text(plugin, clap_id(setSlot), v, text, sizeof(text));
            clap_param_info info{};
            params->get_info(plugin, uint32_t(setSlot), &info);
            const bool ok = std::fabs(v - setValue) < 0.02;
            std::printf("param %d \"%s\": sent %.4f, reads %.4f (%s)%s\n", setSlot, info.name, setValue, v, text, ok ? "" : " MISMATCH");
            if (!ok) code = 2;
        }
    }

#ifdef _WIN32
    if (guiSeconds > 0 && gui && gui->is_api_supported(plugin, CLAP_WINDOW_API_WIN32, false))
    {
        gui->create(plugin, CLAP_WINDOW_API_WIN32, false);
        gui->set_scale(plugin, guiScale > 0 ? guiScale : 1.0);
        uint32_t w = 0, h = 0;
        gui->get_size(plugin, &w, &h);
        gui->set_size(plugin, w, h); // the size at the new scale, as a DAW does
        HWND hwnd = MakeWindow(w, h);
        clap_window win{};
        win.api = CLAP_WINDOW_API_WIN32;
        win.win32 = hwnd;
        gui->set_parent(plugin, &win);
        gui->show(plugin);
        std::vector<float> left(block), right(block);
        float* chans[2] = {left.data(), right.data()};
        clap_audio_buffer outBuf{};
        outBuf.data32 = chans;
        outBuf.channel_count = 2;
        Events events;
        clap_process pr{};
        pr.frames_count = block;
        pr.audio_outputs = &outBuf;
        pr.audio_outputs_count = 1;
        pr.in_events = &events.in;
        pr.out_events = &kNoOutput;
        if (guiAudio && plugin->activate(plugin, double(rate), 1, block)) plugin->start_processing(plugin);
        else guiAudio = false;
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(guiSeconds);
        while (std::chrono::steady_clock::now() < until && IsWindow(hwnd))
        {
            if (g_resizeRequested)
            {
                g_resizeRequested = false;
                FitWindow(hwnd, g_guiW, g_guiH);
                gui->set_size(plugin, g_guiW, g_guiH);
                std::printf("editor resized to %ux%u\n", g_guiW, g_guiH);
            }
            for (int i = 0; guiAudio && i < 2; ++i)
            {
                const clap_event_transport tr = FakeTransport(transport, double(pr.steady_time) / rate);
                pr.transport = transport.empty() ? nullptr : &tr;
                plugin->process(plugin, &pr);
                pr.steady_time += block;
            }
            PumpFor(plugin, 0.02);
        }
        if (!windowShot.empty() && IsWindow(hwnd)) SaveWindowShot(hwnd, windowShot);
        gui->hide(plugin);
        gui->destroy(plugin);
        if (guiAudio)
        {
            // the DAW plays on without the window
            pr.transport = nullptr;
            for (int i = 0; i < 8; ++i, pr.steady_time += block) plugin->process(plugin, &pr);
            plugin->stop_processing(plugin);
            plugin->deactivate(plugin);
        }
        if (IsWindow(hwnd)) DestroyWindow(hwnd);
    }
#endif

    if (!saveFile.empty())
    {
        OutStream out;
        if (!state->save(plugin, &out.s))
        {
            std::fprintf(stderr, "state save failed\n");
            code = 2;
        }
        else
        {
            std::ofstream f(fs::u8path(saveFile), std::ios::binary);
            f.write(reinterpret_cast<const char*>(out.data.data()), std::streamsize(out.data.size()));
            scc::ChameleonState s;
            const bool parsed = scc::ParseChameleonState(out.data, s);
            std::printf("state saved: %zu bytes, plugin %s %s, preset \"%s\", blob %zu bytes, %d slots mapped%s\n", out.data.size(), s.plugin.name.c_str(),
                        s.hasPlugin ? scc::host::FormatName(s.plugin.format) : "-", s.preset.title.c_str(), s.blob.size(),
                        int(std::count_if(s.params.begin(), s.params.end(), [](int64_t id) { return id >= 0; })),
                        parsed ? "" : " (cannot parse!)");
        }
    }

    plugin->destroy(plugin);
    entry->deinit();
    std::fflush(stdout);
#ifdef _WIN32
    // Hosted plugins stay loaded until the process ends; some crash in their static destructors.
    TerminateProcess(GetCurrentProcess(), UINT(code));
#endif
    return code;
}
