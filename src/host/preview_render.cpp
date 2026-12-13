#include "preview_render.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace scc::host
{

namespace
{

// ---------------------------------------------------------------------------- preview phrases
// Kept in step with SampleCloud deploy/surge/server.py: MIDI 60 = C4, velocity 100, 120 BPM.

constexpr double kStep = 0.25; // an eighth at 120 BPM
constexpr double kGate = 0.2;
constexpr uint8_t kVelocity = 100;
constexpr double kTailMax = 2.0;
constexpr double kFade = 0.5;
const double kQuietRms = std::pow(10.0, -70.0 / 20.0);
const double kQuietBelow = std::pow(10.0, -55.0 / 20.0);
constexpr int kChord[] = {0, 7, 12, 15}; // open C minor: C G C Eb

struct NoteEvent
{
    double t;
    int note;
    bool on;
    int velocity;
};

/// Note-ons and note-offs in time order, and when the last note ends.
std::vector<NoteEvent> NoteEvents(const std::vector<Note>& notes, double& lastOff)
{
    std::vector<NoteEvent> ev;
    for (const auto& n : notes)
    {
        const int key = std::clamp(n.note, 0, 127);
        const double start = std::max(0.0, n.start);
        ev.push_back({start, key, true, std::clamp(n.velocity, 1, 127)});
        ev.push_back({start + std::max(0.0, n.length), key, false, 0});
    }
    // note-offs before note-ons at the same moment: a repeated note retriggers cleanly
    std::stable_sort(ev.begin(), ev.end(), [](const NoteEvent& a, const NoteEvent& b) { return a.t != b.t ? a.t < b.t : (!a.on && b.on); });
    lastOff = 0;
    for (const auto& e : ev)
        if (!e.on) lastOff = std::max(lastOff, e.t);
    return ev;
}

double Rms(const std::vector<float>& l, const std::vector<float>& r, size_t from, size_t to)
{
    if (to <= from) return 0;
    double s = 0;
    for (size_t i = from; i < to; ++i) s += double(l[i]) * l[i] + double(r[i]) * r[i];
    return std::sqrt(s / (2.0 * double(to - from)));
}

} // namespace

std::vector<Note> PhraseNotes(const std::string& phrase, int root)
{
    std::vector<Note> ev;
    auto note = [&](double t, int n, double length) { ev.push_back({t, length, std::clamp(root + n, 0, 127), kVelocity}); };
    if (phrase == "note")
    {
        note(0.0, 0, 3.0); // one long note at the root: the timbre alone
    }
    else if (phrase == "chord")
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
    return ev;
}

bool IsPreviewPhrase(const std::string& phrase)
{
    return phrase == "arp-chord" || phrase == "chord" || phrase == "bass" || phrase == "hits" || phrase == "note";
}

PhraseResult RenderPhrase(HostedPlugin& plugin, const std::string& phrase, int root, int rate, int block,
                          const std::function<void()>& pump, const std::atomic<bool>* cancel)
{
    return RenderNotes(plugin, PhraseNotes(phrase, root), rate, block, pump, cancel, kTailMax);
}

PhraseResult RenderNotes(HostedPlugin& plugin, const std::vector<Note>& notes, int rate, int block,
                         const std::function<void()>& pump, const std::atomic<bool>* cancel, double tailMax)
{
    PhraseResult res;
    std::vector<float> bl(static_cast<size_t>(block)), br(static_cast<size_t>(block));
    int64_t transportPos = 0;
    auto run = [&](size_t frames, std::vector<NoteEvent>& pending, bool keep) {
        size_t done = 0;
        while (done < frames && !(cancel && cancel->load()))
        {
            const uint32_t n = uint32_t(std::min<size_t>(size_t(block), frames - done));
            std::vector<MidiEvent> ev;
            const int64_t start = transportPos;
            while (!pending.empty())
            {
                const int64_t at = int64_t(std::llround(pending.front().t * rate));
                if (at >= start + n) break;
                const auto& e = pending.front();
                ev.push_back({uint32_t(std::max<int64_t>(0, at - start)), {uint8_t(e.on ? 0x90 : 0x80), uint8_t(e.note), uint8_t(e.on ? e.velocity : 0)}});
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
            if (pump && (transportPos / block) % 8 == 0) pump();
        }
    };

    // the preset is applied and the effects settle in the first blocks: 0.25 s not kept
    std::vector<NoteEvent> none;
    run(size_t(0.25 * rate), none, false);
    transportPos = 0;

    double lastOff = 0;
    auto events = NoteEvents(notes, lastOff);
    run(size_t(std::llround(lastOff * rate)) + 1, events, true);

    const size_t step = size_t(0.1 * rate);
    double loudest = 0;
    for (size_t i = 0; i < res.l.size(); i += step) loudest = std::max(loudest, Rms(res.l, res.r, i, std::min(res.l.size(), i + step)));
    const double threshold = std::max(kQuietRms, loudest * kQuietBelow);
    int quiet = 0;
    for (double tail = 0; tail < tailMax - 1e-9; tail += 0.1)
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


std::vector<uint8_t> WavFloat32(const std::vector<float>& l, const std::vector<float>& r, int rate)
{
    std::vector<uint8_t> out;
    const uint32_t frames = uint32_t(std::min(l.size(), r.size())), dataBytes = frames * 2 * 4;
    out.reserve(44 + dataBytes);
    auto bytes = [&](const void* p, size_t n) { out.insert(out.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
    auto u32 = [&](uint32_t v) { bytes(&v, 4); };
    auto u16 = [&](uint16_t v) { bytes(&v, 2); };
    bytes("RIFF", 4);
    u32(36 + dataBytes);
    bytes("WAVEfmt ", 8);
    u32(16);
    u16(3); // IEEE float
    u16(2);
    u32(uint32_t(rate));
    u32(uint32_t(rate) * 8);
    u16(8);
    u16(32);
    bytes("data", 4);
    u32(dataBytes);
    for (uint32_t i = 0; i < frames; ++i)
    {
        bytes(&l[i], 4);
        bytes(&r[i], 4);
    }
    return out;
}

} // namespace scc::host
