// Audition: what Listen plays into the synth, block by block. No synth needed.

#include "audition.h"

#include <cmath>
#include <cstdio>

using namespace scc;

namespace
{
int g_failures = 0;
#define CHECK(cond)                                                                       \
    do                                                                                    \
    {                                                                                     \
        if (!(cond))                                                                      \
        {                                                                                 \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

struct Heard
{
    int64_t at;
    bool on;
    int note, velocity;
};

constexpr double kRate = 48000.0;
constexpr uint32_t kBlock = 480; // 10 ms

struct Run
{
    std::vector<Heard> heard;
    int blocks = 0;
    host::Transport last;
};

/// Blocks until it stops playing (at most max), as Process does.
Run Play(Audition& a, int max = 10000, size_t capacity = 64)
{
    Run r;
    for (; r.blocks < max; ++r.blocks)
    {
        std::vector<host::MidiEvent> events;
        events.reserve(capacity);
        host::Transport t;
        const bool playing = a.Fill(events, kBlock, kRate, t);
        for (const auto& e : events) r.heard.push_back({int64_t(r.blocks) * kBlock + e.time, (e.data[0] & 0xF0) == 0x90, e.data[1], e.data[2]});
        if (!playing) break;
        r.last = t;
    }
    return r;
}

void TestPlays()
{
    Audition a;
    CHECK(!a.Playing());
    // the same key twice without a gap: let go, then struck again
    Audition::Take take({{0.0, 0.5, 40, 100}, {0.5, 0.25, 40, 30}}, 96.0, 1.0);
    CHECK(std::abs(take.seconds - 1.75) < 1e-9);
    a.Start(take);
    CHECK(a.Playing() && a.Position() == 0.0);
    const Run r = Play(a);
    CHECK(r.heard.size() == 4);
    CHECK(r.heard[0].at == 0 && r.heard[0].on && r.heard[0].note == 40 && r.heard[0].velocity == 100);
    CHECK(r.heard[1].at == 24000 && !r.heard[1].on);
    CHECK(r.heard[2].at == 24000 && r.heard[2].on && r.heard[2].velocity == 30);
    CHECK(r.heard[3].at == 36000 && !r.heard[3].on);
    // it ends after the release tail, with the transport of the offline render
    CHECK(r.blocks == 175 && !a.Playing());
    CHECK(r.last.playing && r.last.tempo == 96.0 && r.last.samplePos == 174 * int64_t(kBlock));
}

void TestStop()
{
    Audition a;
    Audition::Take chord({{0.0, 4.0, 48, 100}, {0.0, 4.0, 55, 100}}, 120.0, 2.0);
    a.Start(chord);
    CHECK(Play(a, 10).heard.size() == 2);
    a.Stop();
    CHECK(!a.Playing());
    const Run off = Play(a);
    CHECK(off.heard.size() == 2 && !off.heard[0].on && !off.heard[1].on && off.blocks == 0);
    CHECK(Play(a).heard.empty());

    // another one over it: what the first held is let go before the second starts
    a.Start(chord);
    Audition::Take again({{0.0, 4.0, 48, 100}, {0.0, 4.0, 55, 100}}, 120.0, 2.0);
    a.Start(again);
    CHECK(Play(a, 10).heard.size() == 2);
    Audition::Take note({{0.0, 1.0, 48, 90}}, 120.0, 0.0);
    a.Start(note);
    const Run r = Play(a);
    CHECK(r.heard.size() == 4 && !r.heard[0].on && !r.heard[1].on && r.heard[2].on && r.heard[2].at == 0 && !r.heard[3].on);
}

void TestFullBlock()
{
    // a block with no room for them: the notes come in the next one, none is lost
    Audition a;
    std::vector<host::Note> notes;
    for (int i = 0; i < 10; ++i) notes.push_back({0.0, 0.5, 40 + i, 100});
    Audition::Take take(notes, 120.0, 0.0);
    a.Start(take);
    const Run r = Play(a, 10000, 4);
    int held = 0;
    for (const auto& h : r.heard) held += h.on ? 1 : -1;
    CHECK(r.heard.size() == 20 && held == 0);

    Audition::Take none({}, 120.0, 2.0);
    a.Start(none);
    CHECK(!a.Playing());
}
} // namespace

int main()
{
    TestPlays();
    TestStop();
    TestFullBlock();
    if (g_failures) std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    else std::printf("audition: all checks passed\n");
    return g_failures ? 1 : 0;
}
