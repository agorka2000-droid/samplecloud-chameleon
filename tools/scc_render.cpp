// scc-render: hosts one plugin the way Chameleon does, applies a preset and renders a short phrase
// into a WAV file. A test of the host code without a DAW, and of how a plugin takes a preset.
//
//   scc-render <clap|vst3> <module path> [--id <plugin id>] [--preset <file>] [--out <file.wav>]
//              [--save-state <file>] [--load-state <file>] [--rate 48000] [--block 512] [--seconds 3]
//
// Prints the peak and RMS of the result; exit code 0 if the plugin made sound.
//
// With --phrase <arp-chord|chord|bass|hits> [--root 48] it plays the catalog's preview phrase
// instead, the same notes, release tail and fade as SampleCloud's Surge service
// (SampleCloud deploy/surge/server.py), and prints one JSON line: frames, duration_ms, peak, rms,
// silent, faded. SampleCloud's import-odin turns that WAV into the preset's preview.

#include "host/fxp.h"
#include "host/hosted_plugin.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace
{

std::vector<std::string> Args(int argc, char** argv)
{
    std::vector<std::string> out;
#ifdef _WIN32
    int n = 0;
    wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n);
    for (int i = 0; w && i < n; ++i)
    {
        const int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(size_t(len > 0 ? len - 1 : 0), '\0');
        if (len > 1) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), len, nullptr, nullptr);
        out.push_back(s);
    }
    LocalFree(w);
#else
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
#endif
    return out;
}

/// The main thread's run loop: window messages (JUCE plugins post work there) and the plugin's idle.
void Pump(scc::host::HostedPlugin& p)
{
#ifdef _WIN32
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
#endif
    p.Idle();
}

void WriteWav(const std::string& path, const std::vector<float>& l, const std::vector<float>& r, int rate)
{
    std::ofstream f(std::filesystem::u8path(path), std::ios::binary);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    const uint32_t frames = uint32_t(l.size()), dataBytes = frames * 2 * 4;
    f.write("RIFF", 4);
    u32(36 + dataBytes);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(3); // IEEE float
    u16(2);
    u32(uint32_t(rate));
    u32(uint32_t(rate) * 8);
    u16(8);
    u16(32);
    f.write("data", 4);
    u32(dataBytes);
    for (uint32_t i = 0; i < frames; ++i)
    {
        f.write(reinterpret_cast<const char*>(&l[i]), 4);
        f.write(reinterpret_cast<const char*>(&r[i]), 4);
    }
}

// ---------------------------------------------------------------------------- preview phrases
// Kept in step with SampleCloud deploy/surge/server.py: MIDI 60 = C4, velocity 100, 120 BPM.

constexpr double kStep = 0.25; // an eighth at 120 BPM
constexpr double kGate = 0.2;
constexpr uint8_t kVelocity = 100;
constexpr double kTailMax = 2.0;
constexpr double kFade = 0.5;
constexpr double kSilentPeak = 1e-4; // -80 dBFS
const double kQuietRms = std::pow(10.0, -70.0 / 20.0);
const double kQuietBelow = std::pow(10.0, -55.0 / 20.0);
constexpr int kChord[] = {0, 7, 12, 15}; // open C minor: C G C Eb

struct NoteEvent
{
    double t;
    int note;
    bool on;
};

std::vector<NoteEvent> PhraseEvents(const std::string& phrase, int root, double& lastOff)
{
    std::vector<NoteEvent> ev;
    auto note = [&](double t, int n, double length) {
        n = std::clamp(root + n, 0, 127);
        ev.push_back({t, n, true});
        ev.push_back({t + length, n, false});
    };
    if (phrase == "chord")
    {
        for (int n : kChord) note(0.0, n, 4.0);
    }
    else if (phrase == "bass")
    {
        const int line[] = {0, 0, 12, 0, 10, 0, 7, 3};
        for (int i = 0; i < 8; ++i) note(i * kStep, line[i], kGate);
        note(2.0, 0, 1.75);
    }
    else if (phrase == "hits")
    {
        const int line[] = {0, 0, 12, 0, 7, 0, 12, 0};
        for (int i = 0; i < 8; ++i) note(i * kStep, line[i], kGate);
        note(2.0, 0, 0.5);
    }
    else
    {
        const int line[] = {0, 3, 7, 12, 15, 12, 7, 3};
        for (int i = 0; i < 8; ++i) note(i * kStep, line[i], kGate);
        for (int n : kChord) note(2.0, n, 2.0);
    }
    // note-offs before note-ons at the same moment: a repeated note retriggers cleanly
    std::stable_sort(ev.begin(), ev.end(), [](const NoteEvent& a, const NoteEvent& b) { return a.t != b.t ? a.t < b.t : (!a.on && b.on); });
    lastOff = 0;
    for (const auto& e : ev)
        if (!e.on) lastOff = std::max(lastOff, e.t);
    return ev;
}

struct PhraseResult
{
    std::vector<float> l, r;
    double peak = 0, rms = 0;
    bool faded = false;
    int nonFinite = 0;
};

double Rms(const std::vector<float>& l, const std::vector<float>& r, size_t from, size_t to)
{
    if (to <= from) return 0;
    double s = 0;
    for (size_t i = from; i < to; ++i) s += double(l[i]) * l[i] + double(r[i]) * r[i];
    return std::sqrt(s / (2.0 * double(to - from)));
}

/// Plays the phrase, then the release tail in 0.1 s pieces until it is quiet (55 dB under the
/// loudest 0.1 s of the phrase, or under -70 dBFS) or 2 s have passed; a tail still sounding then
/// is faded out over 0.5 s.
PhraseResult RenderPhrase(scc::host::HostedPlugin& plugin, const std::string& phrase, int root, int rate, int block)
{
    using namespace scc::host;
    PhraseResult res;
    std::vector<float> bl(static_cast<size_t>(block)), br(static_cast<size_t>(block));
    int64_t transportPos = 0;
    auto run = [&](size_t frames, std::vector<NoteEvent>& pending, bool keep) {
        size_t done = 0;
        while (done < frames)
        {
            const uint32_t n = uint32_t(std::min<size_t>(size_t(block), frames - done));
            std::vector<MidiEvent> ev;
            const int64_t start = transportPos;
            while (!pending.empty())
            {
                const int64_t at = int64_t(std::llround(pending.front().t * rate));
                if (at >= start + n) break;
                const auto& e = pending.front();
                ev.push_back({uint32_t(std::max<int64_t>(0, at - start)), {uint8_t(e.on ? 0x90 : 0x80), uint8_t(e.note), uint8_t(e.on ? kVelocity : 0)}});
                pending.erase(pending.begin());
            }
            ProcessBlock b;
            b.frames = n;
            b.out[0] = bl.data();
            b.out[1] = br.data();
            b.events = ev.data();
            b.eventCount = uint32_t(ev.size());
            b.transport.valid = true;
            b.transport.playing = true;
            b.transport.tempo = 120.0;
            b.transport.samplePos = transportPos;
            b.transport.songPosBeats = transportPos / double(rate) * 2.0;
            plugin.Process(b);
            if (keep)
            {
                res.l.insert(res.l.end(), bl.begin(), bl.begin() + n);
                res.r.insert(res.r.end(), br.begin(), br.begin() + n);
            }
            transportPos += n;
            done += n;
            if ((transportPos / block) % 8 == 0) Pump(plugin);
        }
    };

    // the preset is applied and the effects settle in the first blocks: 0.25 s not kept
    std::vector<NoteEvent> none;
    run(size_t(0.25 * rate), none, false);
    transportPos = 0;

    double lastOff = 0;
    auto events = PhraseEvents(phrase, root, lastOff);
    run(size_t(std::llround(lastOff * rate)) + 1, events, true);

    const size_t step = size_t(0.1 * rate);
    double loudest = 0;
    for (size_t i = 0; i < res.l.size(); i += step) loudest = std::max(loudest, Rms(res.l, res.r, i, std::min(res.l.size(), i + step)));
    const double threshold = std::max(kQuietRms, loudest * kQuietBelow);
    int quiet = 0;
    for (double tail = 0; tail < kTailMax - 1e-9; tail += 0.1)
    {
        const size_t from = res.l.size();
        run(step, none, true);
        quiet = Rms(res.l, res.r, from, res.l.size()) < threshold ? quiet + 1 : 0;
        if (quiet >= 3) break;
    }
    for (size_t i = 0; i < res.l.size(); ++i)
    {
        if (!std::isfinite(res.l[i])) res.l[i] = 0, ++res.nonFinite;
        if (!std::isfinite(res.r[i])) res.r[i] = 0, ++res.nonFinite;
    }
    res.faded = quiet < 3;
    if (res.faded)
    {
        const size_t k = std::min(res.l.size(), size_t(kFade * rate));
        for (size_t i = 0; i < k; ++i)
        {
            const float g = k > 1 ? 1.0f - float(i) / float(k - 1) : 0.0f;
            res.l[res.l.size() - k + i] *= g;
            res.r[res.r.size() - k + i] *= g;
        }
    }
    else
    {
        // drop the silent pieces the tail check needed, keep 0.1 s of them
        const size_t cut = std::max<size_t>(1, res.l.size() > size_t(0.2 * rate) ? res.l.size() - size_t(0.2 * rate) : 1);
        res.l.resize(cut);
        res.r.resize(cut);
    }
    for (size_t i = 0; i < res.l.size(); ++i) res.peak = std::max(res.peak, double(std::max(std::fabs(res.l[i]), std::fabs(res.r[i]))));
    res.rms = Rms(res.l, res.r, 0, res.l.size());
    return res;
}

} // namespace

int main(int argc, char** argv)
{
    using namespace scc::host;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const auto args = Args(argc, argv);
    Format format = Format::Clap;
    if (args.size() < 3 || !ParseFormat(args[1], format))
    {
        std::fprintf(stderr, "usage: scc-render <clap|vst3> <module> [--id ID] [--preset FILE] [--out WAV] [--save-state F] [--load-state F]\n");
        return 2;
    }
    const std::string modulePath = args[2];
    std::string id, preset, out = "scc_render.wav", saveState, loadState, phrase;
    int rate = 48000, block = 512, root = 48;
    double seconds = 3.0;
    for (size_t i = 3; i + 1 < args.size(); i += 2)
    {
        const std::string& k = args[i];
        const std::string& v = args[i + 1];
        if (k == "--id") id = v;
        else if (k == "--preset") preset = v;
        else if (k == "--out") out = v;
        else if (k == "--save-state") saveState = v;
        else if (k == "--load-state") loadState = v;
        else if (k == "--rate") rate = std::stoi(v);
        else if (k == "--block") block = std::stoi(v);
        else if (k == "--seconds") seconds = std::stod(v);
        else if (k == "--phrase") phrase = v;
        else if (k == "--root") root = std::stoi(v);
    }
    if (!phrase.empty() && phrase != "arp-chord" && phrase != "chord" && phrase != "bass" && phrase != "hits")
    {
        std::fprintf(stderr, "--phrase must be arp-chord, chord, bass or hits\n");
        return 2;
    }

    std::string error;
    auto classes = DescribeModule(format, modulePath, error);
    if (classes.empty())
    {
        std::fprintf(stderr, "scan failed: %s\n", error.c_str());
        return 1;
    }
    const PluginDesc* desc = nullptr;
    for (const auto& c : classes)
        if (id.empty() ? c.instrument : c.id == id)
        {
            desc = &c;
            break;
        }
    if (!desc) desc = &classes.front();
    std::printf("plugin: %s | %s | %s | %s | instrument=%d\n", desc->name.c_str(), desc->vendor.c_str(), desc->version.c_str(),
                desc->id.c_str(), int(desc->instrument));

    auto plugin = LoadPlugin(*desc, error);
    if (!plugin)
    {
        std::fprintf(stderr, "load failed: %s\n", error.c_str());
        return 1;
    }
    if (!plugin->Activate(rate, 1, uint32_t(block)))
    {
        std::fprintf(stderr, "activate failed\n");
        return 1;
    }
    std::printf("latency: %u\n", plugin->Latency());

    if (!loadState.empty())
    {
        std::vector<uint8_t> st;
        if (!ReadFile(loadState, st) || !plugin->LoadState(st))
        {
            std::fprintf(stderr, "load state failed\n");
            return 1;
        }
        std::printf("state loaded: %zu bytes\n", st.size());
    }
    if (!preset.empty())
    {
        if (!plugin->LoadPresetFile(preset, error))
        {
            std::fprintf(stderr, "preset failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("preset applied (%s): %s\n", plugin->PresetRoute().c_str(), preset.c_str());
    }

    const int totalFrames = int(seconds * rate);
    std::vector<float> L(static_cast<size_t>(totalFrames), 0.0f), R(static_cast<size_t>(totalFrames), 0.0f);
    std::vector<float> bl(static_cast<size_t>(block)), br(static_cast<size_t>(block));

    // Some plugins load a preset on their audio thread or their message thread: run a few silent
    // blocks first.
    plugin->StartProcessing();
    for (int i = 0; i < 20; ++i)
    {
        ProcessBlock b;
        b.frames = uint32_t(block);
        b.out[0] = bl.data();
        b.out[1] = br.data();
        plugin->Process(b);
        Pump(*plugin);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    if (!phrase.empty())
    {
        const PhraseResult r = RenderPhrase(*plugin, phrase, root, rate, block);
        plugin->StopProcessing();
        plugin->Deactivate();
        WriteWav(out, r.l, r.r, rate);
        std::printf("{\"phrase\":\"%s\",\"root\":%d,\"sample_rate\":%d,\"frames\":%zu,\"duration_ms\":%.0f,\"peak\":%.8g,\"rms\":%.8g,"
                    "\"silent\":%s,\"faded\":%s,\"nonfinite\":%d,\"route\":\"%s\"}\n",
                    phrase.c_str(), root, rate, r.l.size(), r.l.size() * 1000.0 / rate, r.peak, r.rms, r.peak < kSilentPeak ? "true" : "false",
                    r.faded ? "true" : "false", r.nonFinite, plugin->PresetRoute().c_str());
        std::fflush(stdout);
        plugin.reset();
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 0);
#endif
        return 0;
    }

    // C minor chord for 60% of the time, then release.
    const int chord[] = {48, 60, 63, 67};
    const int offAt = int(totalFrames * 0.6);
    for (int pos = 0; pos < totalFrames; pos += block)
    {
        const int n = std::min(block, totalFrames - pos);
        std::vector<MidiEvent> ev;
        if (pos == 0)
            for (int k : chord) ev.push_back({0, {0x90, uint8_t(k), 100}});
        if (offAt >= pos && offAt < pos + n)
            for (int k : chord) ev.push_back({uint32_t(offAt - pos), {0x80, uint8_t(k), 0}});
        ProcessBlock b;
        b.frames = uint32_t(n);
        b.out[0] = bl.data();
        b.out[1] = br.data();
        b.events = ev.data();
        b.eventCount = uint32_t(ev.size());
        b.transport.valid = true;
        b.transport.playing = true;
        b.transport.tempo = 120.0;
        b.transport.samplePos = pos;
        b.transport.songPosBeats = pos / double(rate) * 2.0;
        plugin->Process(b);
        std::copy(bl.begin(), bl.begin() + n, L.begin() + pos);
        std::copy(br.begin(), br.begin() + n, R.begin() + pos);
        if ((pos / block) % 8 == 0) Pump(*plugin);
    }
    plugin->StopProcessing();

    if (!saveState.empty())
    {
        std::vector<uint8_t> st;
        if (plugin->SaveState(st))
        {
            std::ofstream f(std::filesystem::u8path(saveState), std::ios::binary);
            f.write(reinterpret_cast<const char*>(st.data()), std::streamsize(st.size()));
            std::printf("state saved: %zu bytes\n", st.size());
        }
        else
            std::printf("state save failed\n");
    }
    plugin->Deactivate();

    double peak = 0, sum = 0;
    for (size_t i = 0; i < L.size(); ++i)
    {
        peak = std::max(peak, double(std::max(std::fabs(L[i]), std::fabs(R[i]))));
        sum += double(L[i]) * L[i] + double(R[i]) * R[i];
    }
    const double rms = std::sqrt(sum / (2.0 * double(L.size())));
    WriteWav(out, L, R, rate);
    std::printf("rendered %s: peak %.1f dBFS, rms %.1f dBFS\n", out.c_str(), 20 * std::log10(std::max(peak, 1e-9)),
                20 * std::log10(std::max(rms, 1e-9)));
    std::fflush(stdout);
    plugin.reset();
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), peak > 1e-4 ? 0 : 3);
#endif
    return peak > 1e-4 ? 0 : 3;
}
