// scc-render: hosts one plugin the way Chameleon does, applies a preset and renders a short phrase
// into a WAV file. A test of the host code without a DAW, and of how a plugin takes a preset.
//
//   scc-render <clap|vst3> <module path> [--id <plugin id>] [--preset <file>] [--out <file.wav>]
//              [--save-state <file>] [--load-state <file>] [--save-preset <file>] [--rate 48000]
//              [--block 512] [--seconds 3]
//
// Prints the peak and RMS of the result; exit code 0 if the plugin made sound. --save-preset writes
// the sound after --preset / --load-state as the preset file Chameleon uploads (.vstpreset for VST3,
// .clap-preset for CLAP; the extension is added).
//
// With --phrase <arp-chord|chord|bass|hits|note> [--root 48] it plays the catalog's preview phrase
// (or "note": one note at the root held 3 s, the timbre the catalog keeps beside each preview)
// instead, the same notes, release tail and fade as SampleCloud's Surge service
// (SampleCloud deploy/surge/server.py), and prints one JSON line: frames, duration_ms, peak, rms,
// silent, faded. SampleCloud's import-odin turns that WAV into the preset's preview.
//
// With --notes "C3:0:1.5:100,G3:0.5" it plays those notes instead (each NOTE[:start[:length[:velocity]]],
// seconds; defaults 0, 1, 100) with up to 2 s of release tail. --analyze then prints the sound
// analysis Chameleon's MCP server returns, and --png <prefix> writes <prefix>-spectrogram.png and
// <prefix>-spectrum.png.

#include "host/fxp.h"
#include "host/hosted_plugin.h"
#include "host/preview_render.h"
#include "host/sound_analysis.h"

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

bool ParseNotes(const std::string& text, std::vector<scc::host::Note>& notes)
{
    size_t pos = 0;
    while (pos <= text.size())
    {
        const size_t comma = std::min(text.find(',', pos), text.size());
        std::vector<std::string> f;
        for (size_t a = pos; a <= comma;)
        {
            const size_t b = std::min(text.find(':', a), comma);
            f.push_back(text.substr(a, b - a));
            a = b + 1;
        }
        scc::host::Note n;
        n.length = 1.0;
        if (f.empty() || !scc::host::ParseNoteName(f[0], n.note)) return false;
        try
        {
            if (f.size() > 1 && !f[1].empty()) n.start = std::stod(f[1]);
            if (f.size() > 2 && !f[2].empty()) n.length = std::stod(f[2]);
            if (f.size() > 3 && !f[3].empty()) n.velocity = std::stoi(f[3]);
        }
        catch (...)
        {
            return false;
        }
        notes.push_back(n);
        pos = comma + 1;
    }
    return !notes.empty();
}

void WriteBytes(const std::string& path, const std::vector<uint8_t>& bytes)
{
    std::ofstream f(std::filesystem::u8path(path), std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

void WriteWav(const std::string& path, const std::vector<float>& l, const std::vector<float>& r, int rate)
{
    const auto bytes = scc::host::WavFloat32(l, r, rate);
    std::ofstream f(std::filesystem::u8path(path), std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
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
    std::string id, preset, out = "scc_render.wav", saveState, loadState, phrase, savePreset, notesText, png;
    bool analyze = false;
    int rate = 48000, block = 512, root = 48;
    double seconds = 3.0;
    for (size_t i = 3; i < args.size(); i += 2)
    {
        const std::string& k = args[i];
        if (k == "--analyze")
        {
            analyze = true;
            --i;
            continue;
        }
        if (i + 1 >= args.size()) break;
        const std::string& v = args[i + 1];
        if (k == "--id") id = v;
        else if (k == "--preset") preset = v;
        else if (k == "--out") out = v;
        else if (k == "--save-state") saveState = v;
        else if (k == "--load-state") loadState = v;
        else if (k == "--save-preset") savePreset = v;
        else if (k == "--rate") rate = std::stoi(v);
        else if (k == "--block") block = std::stoi(v);
        else if (k == "--seconds") seconds = std::stod(v);
        else if (k == "--phrase") phrase = v;
        else if (k == "--root") root = std::stoi(v);
        else if (k == "--notes") notesText = v;
        else if (k == "--png") png = v;
    }
    std::vector<Note> notes;
    if (!notesText.empty() && !ParseNotes(notesText, notes))
    {
        std::fprintf(stderr, "--notes: NOTE[:start[:length[:velocity]]],...  e.g. C3:0:1.5:100,G3:0.5\n");
        return 2;
    }
    if (!phrase.empty() && !IsPreviewPhrase(phrase))
    {
        std::fprintf(stderr, "--phrase must be arp-chord, chord, bass, hits or note\n");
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
    // a crash in the plugin is caught (guarded_plugin.cpp): say so, and that this process lived on
    auto crashed = [&] {
        if (!plugin->Crashed()) return false;
        std::printf("caught: %s\n", plugin->CrashReport().c_str());
        std::fflush(stdout);
        return true;
    };
    if (!plugin->Activate(rate, 1, uint32_t(block)))
    {
        std::fprintf(stderr, "activate failed\n");
        return crashed() ? 4 : 1;
    }
    std::printf("latency: %u\n", plugin->Latency());

    if (!loadState.empty())
    {
        std::vector<uint8_t> st;
        if (!ReadFile(loadState, st) || !plugin->LoadState(st))
        {
            std::fprintf(stderr, "load state failed\n");
            return crashed() ? 4 : 1;
        }
        std::printf("state loaded: %zu bytes\n", st.size());
    }
    if (!preset.empty())
    {
        if (!plugin->LoadPresetFile(preset, error))
        {
            std::fprintf(stderr, "preset failed: %s\n", error.c_str());
            return crashed() ? 4 : 1;
        }
        std::printf("preset applied (%s): %s\n", plugin->PresetRoute().c_str(), preset.c_str());
    }

    if (!savePreset.empty())
    {
        std::vector<uint8_t> bytes;
        std::string ext;
        if (!plugin->SavePreset(bytes, ext))
        {
            std::fprintf(stderr, "save preset failed\n");
            return 1;
        }
        const std::string path = savePreset + ext;
        std::ofstream f(std::filesystem::u8path(path), std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        std::printf("preset saved: %s (%zu bytes)\n", path.c_str(), bytes.size());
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

    // --save-state: after the render, the synth as it played
    auto saveStateNow = [&] {
        if (saveState.empty()) return;
        std::vector<uint8_t> st;
        if (plugin->SaveState(st))
        {
            std::ofstream f(std::filesystem::u8path(saveState), std::ios::binary);
            f.write(reinterpret_cast<const char*>(st.data()), std::streamsize(st.size()));
            std::printf("state saved: %zu bytes\n", st.size());
        }
        else
            std::printf("state save failed\n");
    };

    if (!notes.empty())
    {
        const PhraseResult r = RenderNotes(*plugin, notes, rate, block, [&] { Pump(*plugin); });
        plugin->StopProcessing();
        saveStateNow();
        plugin->Deactivate();
        const bool broke = crashed();
        WriteWav(out, r.l, r.r, rate);
        std::printf("rendered %s: %zu frames, peak %.1f dBFS\n", out.c_str(), r.l.size(), 20 * std::log10(std::max(r.peak, 1e-9)));
        if (analyze) std::printf("%s\n", AnalyzeSound(r.l, r.r, rate, notes).dump(2).c_str());
        if (!png.empty())
        {
            const auto& first = *std::min_element(notes.begin(), notes.end(), [](const Note& a, const Note& b) { return a.start < b.start; });
            const double from = first.start + std::min(0.1, first.length * 0.3);
            WriteBytes(png + "-spectrogram.png", SpectrogramPng(r.l, r.r, rate));
            WriteBytes(png + "-spectrum.png", SpectrumPng(r.l, r.r, rate, from, std::min(first.start + first.length, from + 1.0),
                                                          440.0 * std::pow(2.0, (first.note - 69) / 12.0)));
            std::printf("pictures: %s-spectrogram.png, %s-spectrum.png\n", png.c_str(), png.c_str());
        }
        std::fflush(stdout);
        plugin.reset();
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), broke ? 4 : r.peak < kPreviewSilentPeak ? 3 : 0);
#endif
        return broke ? 4 : 0;
    }

    if (!phrase.empty())
    {
        const PhraseResult r = RenderPhrase(*plugin, phrase, root, rate, block, [&] { Pump(*plugin); });
        plugin->StopProcessing();
        plugin->Deactivate();
        WriteWav(out, r.l, r.r, rate);
        std::printf("{\"phrase\":\"%s\",\"root\":%d,\"sample_rate\":%d,\"frames\":%zu,\"duration_ms\":%.0f,\"peak\":%.8g,\"rms\":%.8g,"
                    "\"silent\":%s,\"faded\":%s,\"nonfinite\":%d,\"route\":\"%s\"}\n",
                    phrase.c_str(), root, rate, r.l.size(), r.l.size() * 1000.0 / rate, r.peak, r.rms, r.peak < kPreviewSilentPeak ? "true" : "false",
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

    saveStateNow();
    plugin->Deactivate();
    const bool broke = crashed();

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
    const int code = broke ? 4 : peak > 1e-4 ? 0 : 3;
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), UINT(code));
#endif
    return code;
}
