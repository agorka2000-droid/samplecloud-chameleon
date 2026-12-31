// Patterns: reading them, the notes they play, the .mid they are dragged out as, and PatternPlayer
// block by block: the loop, the tempo, the DAW's song, and that nothing is left behind. No synth needed.
// pattern-test <pattern.json> <transpose> <roll> <bpm> <out.mid> writes one file, to compare with sample.cloud's.

#include "chameleon_state.h"
#include "pattern_player.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

using namespace scc;
using nlohmann::json;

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

constexpr double kRate = 48000.0;
constexpr uint32_t kBlock = 480;     // 10 ms
constexpr int64_t kBeat120 = 24000; // frames in a quarter note at 120 BPM

json Phrase(int bars, json notes, json controls = json::array())
{
    return {{"id", "pat_1"}, {"name", "Test"}, {"role", "bass"}, {"mode", "phrase"}, {"bpm", 120}, {"bars", bars}, {"meter", {4, 4}},
            {"key", {{"tonic", 0}, {"scale", "minor"}}}, {"chords", nullptr}, {"rolled", false},
            {"data", {{"ppq", 480}, {"notes", notes}, {"controls", controls}, {"chords", json::array()}}}};
}

/// Two chords of a bar each, the first one rolled, sharing the C.
json Chords()
{
    json j = Phrase(2, {{0, 300, 48, 90}, {120, 300, 52, 80}, {240, 300, 55, 70}, {1920, 100, 48, 90}, {1920, 100, 53, 90}});
    j["mode"] = "chords";
    j["rolled"] = true;
    j["data"]["chords"] = {0, 1920};
    return j;
}

Pattern Get(const json& j)
{
    auto p = ParsePattern(j);
    CHECK(p.has_value());
    return p ? *p : Pattern{};
}

struct Heard
{
    int64_t at;
    int status, a, b;
    bool On() const { return status == 0x90 && b > 0; }
    bool Off() const { return status == 0x80; }
};

/// The DAW and the synth: what the synth gets, and what it holds afterwards.
struct Rig
{
    PatternPlayer player;
    std::vector<Heard> heard;
    int64_t frame = 0;
    std::map<int, int> voices;   ///< key -> note-ons without their note-off
    std::map<int, int> controls; ///< controller -> value, for the ones that were sent
    host::Transport last;

    bool hasTempo = false;
    host::Transport daw;
    size_t capacity = 256;
    bool muted = false;

    void Play(const Pattern& p, const PatternPlay& play = {})
    {
        PatternPlayer::Loop loop(p, play);
        player.Play(loop);
    }
    void Change(const Pattern& p, const PatternPlay& play)
    {
        PatternPlayer::Loop loop(p, play);
        player.Change(loop);
    }
    void Block(std::vector<host::MidiEvent> user = {})
    {
        std::vector<host::MidiEvent> events;
        events.reserve(capacity);
        for (const auto& e : user) events.push_back(e);
        last = daw;
        player.Fill(events, kBlock, kRate, last, hasTempo, muted);
        std::stable_sort(events.begin(), events.end(), [](const host::MidiEvent& a, const host::MidiEvent& b) { return a.time < b.time; });
        for (const auto& e : events)
        {
            CHECK(e.time < kBlock);
            const Heard h{frame + e.time, e.data[0], e.data[1], e.data[2]};
            heard.push_back(h);
            if (h.On()) ++voices[h.a];
            if (h.Off()) voices.erase(h.a);
            if (h.status == 0xB0) controls[h.a] = h.b;
            if (h.status == 0xD0) controls[kPressure] = h.a;
            if (h.status == 0xE0) controls[kPitchBend] = h.a | (h.b << 7);
        }
        frame += kBlock;
        if (daw.playing) daw.songPosBeats += kBlock / kRate * daw.tempo / 60.0;
    }
    void Blocks(int n)
    {
        while (n-- > 0) Block();
    }
    std::vector<Heard> Ons(int key = -1) const
    {
        std::vector<Heard> out;
        for (const auto& h : heard)
            if (h.On() && (key < 0 || h.a == key)) out.push_back(h);
        return out;
    }
};

bool Near(int64_t a, int64_t b) { return std::llabs(a - b) <= 1; }

void TestParse()
{
    const Pattern p = Get(Phrase(1, {{480, 960, 40, 200}, {0, 5000, 36, 0}, {480, 10, 36, 100}, {1920, 10, 50, 100}, {5, 10, 128, 100}},
                                 {{10, 64, 127}, {20, 64, 127}, {30, 7, 100}, {40, 74, 64}, {50, 129, 20000}}));
    // in order, inside the bar, velocities in range, a key struck again cuts its note before
    CHECK(p.notes.size() == 3 && p.notes[0].note == 36 && p.notes[0].length == 480 && p.notes[0].velocity == 1);
    CHECK(p.notes[1].note == 36 && p.notes[2].note == 40 && p.notes[2].velocity == 127);
    // no controller a pattern does not keep, none that says what it already was
    CHECK(p.controls.size() == 2 && p.controls[0].controller == 64 && p.controls[1].controller == kPitchBend && p.controls[1].value == 16383);
    CHECK(!ParsePattern(Phrase(1, json::array())) && !ParsePattern(json("x")) && !ParsePattern(json{{"id", "a"}}));

    // through the project and back
    ChameleonState s;
    s.pattern.pattern = std::make_shared<const Pattern>(Get(Chords()));
    s.pattern.settings = {false, 93.5, 4, -1, 2.0};
    s.pattern.filters.genre = "electronic/house";
    s.pattern.filters.controllers = {"sustain"};
    s.pattern.filters.bars = 4;
    ChameleonState back;
    CHECK(ParseChameleonState(SerializeChameleonState(s), back) && back.pattern.pattern);
    CHECK(back.pattern.settings == s.pattern.settings && back.pattern.filters == s.pattern.filters);
    CHECK(back.pattern.pattern && PatternToJson(*back.pattern.pattern) == PatternToJson(*s.pattern.pattern));
    CHECK(ParseChameleonState(SerializeChameleonState({}), back) && !back.pattern.pattern && back.pattern.settings == PatternSettings{});
}

void TestNotes()
{
    const Pattern p = Get(Chords());
    auto n = PlayedNotes(p, {});
    // held to the next chord, a moment short of it, the last to the end
    CHECK(n.size() == 5 && n[0].at + n[0].length == 1910 && n[1].at == 120 && n[1].at + n[1].length == 1910);
    CHECK(n[3].at == 1920 && n[3].at + n[3].length == 3840);
    n = PlayedNotes(p, {2, 0.0});
    CHECK(n[0].note == 50 && n[2].at == 0 && n[2].at + n[2].length == 1910);
    n = PlayedNotes(p, {0, 2.0});
    CHECK(n[2].at == 480);
    CHECK(PlayedNotes(p, {80, 1.0}).empty());

    // the user's own patterns come as seconds
    const auto own = PatternFromNotes("pat_2", "Mine", {{0.0, 0.5, 60, 100}, {3.5, 0.51, 62, 90}}, 120.0);
    CHECK(own && own->bars == 2 && own->notes[1].at == 3360 && own->Ticks() == 3840);
    CHECK(!PatternFromNotes("pat_2", "Long", {{0.0, 40.0, 60, 100}}, 120.0));

    CHECK(KeyName(3, "major") == "Eb major" && KeyName(1, "minor") == "C# minor" && KeyName(0, "dorian") == "C dorian" && KeyName(-1, "").empty());
    CHECK(KeyShift(0, 7) == -5 && KeyShift(0, 6) == 6 && KeyShift(11, 0) == 1 && KeyShift(5, 5) == 0);
    Pattern names = p;
    names.scale = "major";
    names.chords = "Dm9 – G13/B – C6/9 – Bbmaj7";
    CHECK(TransposedChords(names, 2) == "Em9 – A13/C# – D6/9 – Cmaj7");
    CHECK(TransposedChords(names, 12) == names.chords);

    PatternSettings s;
    s.tonic = 9;
    s.octave = 1;
    CHECK(s.For(p).transpose == 9 && s.For(p).roll == 1.0);
    Pattern drums = p;
    drums.role = "drums";
    CHECK(s.For(drums).transpose == 0);
}

void TestMidiFile()
{
    const auto bytes = WriteMidiFile(Get(Phrase(1, {{0, 480, 60, 100}}, {{0, 64, 127}})), {1, 1.0}, 90.0);
    const std::vector<uint8_t> want = {
        'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, 1, 0xE0, 'M', 'T', 'r', 'k', 0, 0, 0, 45,
        0, 0xFF, 3, 4, 'T', 'e', 's', 't',
        0, 0xFF, 0x51, 3, 0x0A, 0x2C, 0x2B, // 666667 microseconds
        0, 0xFF, 0x58, 4, 4, 2, 24, 8,
        0, 0xB0, 64, 127, 0, 0x90, 61, 100, 0x83, 0x60, 0x80, 61, 0,
        0x8B, 0x20, 0xB0, 64, 0, 0, 0xFF, 0x2F, 0}; // the pedal goes up at the bar's end, 1440 ticks on
    CHECK(bytes == want);
    // the file to drag: a name a file system takes; another version beside the one that is there
    const auto dir = std::filesystem::temp_directory_path() / "scc-pattern-test";
    std::filesystem::remove_all(dir);
    Pattern named = Get(Phrase(1, {{0, 480, 60, 100}}));
    named.name = "A/B: c?";
    std::string error;
    const auto file = [&](double roll, double bpm) {
        const auto path = std::filesystem::u8path(WritePatternFileIn(dir.u8string(), named, {int(roll), 1.0}, bpm, "Eb minor", error));
        return path.filename().u8string();
    };
    CHECK(file(0, 120) == "A_B_ c_ - Eb minor - 120 BPM.mid" && file(0, 120) == "A_B_ c_ - Eb minor - 120 BPM.mid");
    CHECK(file(1, 120) == "A_B_ c_ - Eb minor - 120 BPM (2).mid" && file(0, 92.5) == "A_B_ c_ - Eb minor - 92.50 BPM.mid" && error.empty());
    std::filesystem::remove_all(dir);
    Pattern drums = Get(Phrase(1, {{0, 480, 36, 100}}));
    drums.role = "drums";
    const auto d = WriteMidiFile(drums, {}, 120.0);
    CHECK(std::find(d.begin(), d.end(), uint8_t(0x99)) != d.end());
}

void TestLoops()
{
    // a note on each beat of one bar; round after round on the sample
    Rig r;
    r.player.SetTempo(120.0, true);
    r.Play(Get(Phrase(1, {{0, 240, 36, 100}, {480, 240, 38, 100}, {960, 240, 40, 100}, {1440, 480, 41, 100}})));
    CHECK(r.player.Playing() && !r.player.Heard());
    r.Blocks(200 * 5);
    const auto ons = r.Ons();
    CHECK(ons.size() == 20);
    for (size_t i = 0; i < ons.size(); ++i) CHECK(Near(ons[i].at, int64_t(i) * kBeat120));
    // the last note ends with the bar, before the next round begins
    CHECK(r.voices.empty() || r.voices.size() == 1);
    CHECK(r.player.Heard() && r.last.playing && r.last.tempo == 120.0 && r.last.valid);

    // three rounds inside one block: none is lost (a very fast tempo)
    Rig fast;
    fast.player.SetTempo(999.0, false);
    fast.Play(Get(Phrase(1, {{0, 10, 36, 100}})));
    fast.Blocks(1000);
    CHECK(fast.Ons().size() == size_t(std::ceil(10.0 * 999.0 / 240.0)));
}

void TestTempo()
{
    const Pattern p = Get(Phrase(1, {{0, 240, 36, 100}, {960, 240, 40, 100}}));
    Rig r;
    r.player.SetTempo(60.0, true); // the DAW gives no tempo: the pattern's own
    r.Play(p);
    r.Blocks(300);
    CHECK(r.Ons().size() == 2 && Near(r.Ons()[1].at, 96000));
    // faster in the middle: the place stays, from here on in the new tempo
    r.player.SetTempo(120.0, true);
    r.Blocks(100);
    CHECK(r.Ons().size() == 3 && Near(r.Ons()[2].at, 144000 + 24000));

    // the DAW is stopped but has a tempo
    Rig d;
    d.hasTempo = true;
    d.daw.tempo = 90.0;
    d.player.SetTempo(60.0, true);
    d.Play(p);
    d.Blocks(200);
    CHECK(d.Ons().size() == 2 && Near(d.Ons()[1].at, 64000) && d.last.tempo == 90.0 && d.last.playing);
    // not followed
    d.player.SetTempo(60.0, false);
    d.Play(p);
    d.Blocks(1);
    CHECK(d.last.tempo == 60.0);
}

void TestSong()
{
    // two bars; the DAW plays from its second bar: the pattern is in its second bar too
    const Pattern p = Get(Phrase(2, {{0, 1920, 36, 100}, {1920, 960, 38, 100}, {2880, 960, 40, 100}}));
    Rig r;
    r.hasTempo = true;
    r.daw.valid = r.daw.playing = true;
    r.daw.tempo = 120.0;
    r.daw.songPosBeats = 5.0; // the second beat of the second bar
    r.player.SetTempo(90.0, true);
    r.Play(p);
    r.Blocks(1);
    CHECK(r.Ons().size() == 1 && r.Ons()[0].a == 38 && r.Ons()[0].at == 0); // sounds there, so it is struck
    CHECK(std::abs(r.last.songPosBeats - 5.0) < 1e-9);                       // the synth keeps the DAW's transport
    r.Blocks(200);
    CHECK(r.Ons().size() == 3 && r.Ons()[1].a == 40 && Near(r.Ons()[1].at, kBeat120) && r.Ons()[2].a == 36 && Near(r.Ons()[2].at, 3 * kBeat120));

    // the song jumps back: what sounded ends, what sounds there begins, one voice in all
    r.daw.songPosBeats = 6.5;
    r.Blocks(1);
    CHECK(r.voices.size() == 1 && r.voices.count(40) == 1);
    // the DAW stops: the pattern goes on from there without a break
    const size_t before = r.heard.size();
    r.daw.playing = false;
    r.Blocks(70);
    CHECK(r.heard.size() == before);
    r.Blocks(10);
    CHECK(r.voices.size() == 1 && r.voices.count(36) == 1);
    // and All Notes Off that some DAWs send then does not leave a silent bar
    r.Block({{0, {0xB0, 123, 0}}});
    r.voices.clear();
    r.Blocks(1);
    CHECK(r.voices.size() == 1 && r.voices.count(36) == 1);

    // small steps back and forth of the DAW's clock are no jumps
    Rig j;
    j.hasTempo = true;
    j.daw.valid = j.daw.playing = true;
    j.daw.tempo = 120.0;
    j.player.SetTempo(120.0, true);
    j.Play(Get(Phrase(1, {{0, 240, 36, 100}, {480, 240, 38, 100}, {960, 240, 40, 100}, {1440, 480, 41, 100}})));
    for (int i = 0; i < 800; ++i)
    {
        const double exact = j.daw.songPosBeats;
        j.daw.songPosBeats += (i % 3 - 1) * 0.004;
        if (j.daw.songPosBeats < 0) j.daw.songPosBeats = 0;
        j.Block();
        j.daw.songPosBeats = exact + kBlock / kRate * 2.0;
    }
    CHECK(j.Ons().size() == 16);
}

void TestStop()
{
    // a chord under a held pedal, the wheel up, the pitch bent
    const json controls = {{0, 64, 127}, {10, 1, 90}, {20, 129, 12000}, {30, 11, 40}, {40, 74, 100}, {50, 128, 60}};
    const Pattern p = Get(Phrase(1, {{0, 1900, 48, 100}, {0, 1900, 55, 100}, {0, 1900, 60, 100}}, controls));
    const auto clean = [](const Rig& r) {
        auto at = [&](int c) { return r.controls.count(c) ? r.controls.at(c) : -1; };
        return r.voices.empty() && at(64) == 0 && at(1) == 0 && at(kPitchBend) == 8192 && at(11) == 127 && at(74) == 64 && at(kPressure) == 0;
    };
    Rig r;
    r.player.SetTempo(120.0, false);
    r.Play(p);
    r.Blocks(30);
    CHECK(r.voices.size() == 3 && r.controls[1] == 90 && r.controls[kPitchBend] == 12000);
    r.player.Stop();
    CHECK(r.player.LettingGo());
    r.Blocks(1);
    CHECK(clean(r) && !r.player.LettingGo());
    const size_t n = r.heard.size();
    r.Blocks(300);
    CHECK(r.heard.size() == n);

    // stopped before the DAW ran a single block: nothing sounds
    r.Play(p);
    r.player.Stop();
    r.Blocks(100);
    CHECK(r.Ons().size() == 3 && r.voices.empty());

    // wherever it is stopped
    for (int blocks = 1; blocks < 420; blocks += 7)
    {
        Rig x;
        x.player.SetTempo(120.0, false);
        x.Play(p);
        x.Blocks(blocks);
        x.player.Stop();
        x.Blocks(2);
        CHECK(clean(x));
    }

    // each round begins with the controllers at rest: the wheel moves late in the bar
    Rig round;
    round.player.SetTempo(120.0, false);
    round.Play(Get(Phrase(1, {{0, 240, 48, 100}}, {{960, 1, 90}})));
    round.Blocks(150);
    CHECK(round.controls[1] == 90);
    round.Blocks(60);
    CHECK(round.controls[1] == 0);

    // a block with little room: late, but nothing is lost
    Rig tight;
    tight.capacity = 2;
    tight.player.SetTempo(120.0, false);
    tight.Play(p);
    tight.Blocks(20);
    CHECK(tight.voices.size() == 3);
    tight.player.Stop();
    tight.Blocks(10);
    CHECK(clean(tight));

    // another pattern in its place: the wheel only the first one moves goes back
    Rig next;
    next.player.SetTempo(120.0, false);
    next.Play(p);
    next.Blocks(30);
    next.Play(Get(Phrase(1, {{0, 1900, 36, 100}})));
    next.Blocks(1);
    CHECK(next.voices.size() == 1 && next.voices.count(36) && next.controls[64] == 0 && next.controls[1] == 0 && next.controls[kPitchBend] == 8192);
}

void TestSwitch()
{
    const Pattern p = Get(Chords());
    Rig r;
    r.player.SetTempo(120.0, false);
    r.Play(p);
    r.Blocks(100); // the middle of the first chord
    CHECK(r.voices.size() == 3);
    // another preset: the synth lets go, the chord is struck again and the pattern is where it was
    const size_t before = r.Ons().size();
    r.player.Resync();
    r.Blocks(1);
    CHECK(r.Ons().size() == before + 3 && r.voices.size() == 3 && r.voices[48] == 1);
    r.Blocks(100);
    CHECK(r.voices.size() == 2 && r.voices.count(53));

    // another synth loads: nothing is begun until its preset is in, and time goes on
    r.muted = true;
    r.Blocks(1);
    CHECK(r.voices.empty());
    const size_t quiet = r.Ons().size();
    r.Blocks(300); // 5 s in, the second bar of the second round begins at 6 s
    CHECK(r.Ons().size() == quiet);
    r.muted = false;
    r.Blocks(1);
    CHECK(r.voices.size() == 3 && r.voices.count(52)); // the first chord of that round

    // a tone up while it plays: only the new chord sounds; the place is kept
    r.Change(p, {2, 1.0});
    r.Blocks(1);
    CHECK(r.voices.size() == 3 && r.voices.count(50) && r.voices.count(54) && r.voices.count(57));
    // another roll: a chord that sounds is left alone
    const size_t struck = r.Ons().size();
    r.Change(p, {2, 0.0});
    r.Blocks(1);
    CHECK(r.Ons().size() == struck && r.voices.size() == 3);

    // under a held pedal: it goes up between the old notes and the new ones, or they would ring on
    const Pattern held = Get(Phrase(1, {{0, 1900, 48, 100}}, {{0, 64, 127}}));
    for (const bool key : {false, true})
    {
        Rig x;
        x.player.SetTempo(120.0, false);
        x.Play(held);
        x.Blocks(50);
        x.heard.clear();
        if (key) x.Change(held, {5, 1.0});
        else x.player.Resync();
        x.Blocks(1);
        CHECK(x.heard.size() == 4 && x.heard[0].Off() && x.heard[1].status == 0xB0 && x.heard[1].a == 64 && x.heard[1].b == 0 &&
              x.heard[2].status == 0xB0 && x.heard[2].b == 127 && x.heard[3].On() && x.heard[3].a == (key ? 53 : 48));
    }
}

void TestKeyboard()
{
    const Pattern p = Get(Phrase(1, {{0, 480, 48, 100}, {960, 480, 48, 100}}));
    Rig r;
    r.player.SetTempo(120.0, false);
    r.Block({{0, {0x90, 60, 100}}}); // held before the pattern starts
    r.Play(p);
    r.Blocks(20);
    CHECK(r.voices.size() == 2);
    // the user plays the pattern's own key and lets go: the pattern's note goes on, then ends
    r.Block({{0, {0x90, 48, 80}}});
    r.Block({{0, {0x80, 48, 0}}});
    CHECK(r.voices.count(48) == 1);
    r.Blocks(40);
    CHECK(r.voices.count(48) == 0 && r.voices.count(60) == 1);
    // the user holds it over the end of the pattern's note: it sounds until the user lets go
    r.Blocks(45); // the pattern struck it again at 1 s
    CHECK(r.voices.count(48) == 1);
    r.Block({{0, {0x90, 48, 80}}});
    r.Blocks(60);
    CHECK(r.voices.count(48) == 1);
    r.Block({{0, {0x80, 48, 0}}});
    CHECK(r.voices.count(48) == 0);
    // stopping lets go of the pattern's keys, not of the user's; the user's wheel stays
    r.Block({{0, {0xB0, 1, 33}}});
    r.player.Stop();
    r.Blocks(2);
    CHECK(r.voices.size() == 1 && r.voices.count(60) == 1 && r.controls[1] == 33);
    // with nothing playing the keyboard passes untouched
    const size_t n = r.heard.size();
    r.Block({{5, {0x90, 62, 100}}, {9, {0x80, 62, 0}}, {9, {0x91, 62, 1}}});
    CHECK(r.heard.size() == n + 3);

    // the pattern moves the wheel the user has at 33: stopped, it is the user's again
    r.Play(Get(Phrase(1, {{0, 480, 48, 100}}, {{0, 1, 100}})));
    r.Blocks(5);
    CHECK(r.controls[1] == 100);
    r.player.Stop();
    r.Blocks(1);
    CHECK(r.controls[1] == 33);
}

int WriteOne(char** a)
{
    std::ifstream in(a[1], std::ios::binary);
    const json j = json::parse(in, nullptr, false);
    const auto all = j.is_array() ? j : json::array({j});
    const PatternPlay play{std::atoi(a[2]), std::atof(a[3])};
    std::ofstream out(a[5], std::ios::binary);
    for (const auto& one : all)
    {
        const auto p = ParsePattern(one);
        if (!p) return 1;
        const double bpm = std::atof(a[4]);
        const auto bytes = WriteMidiFile(*p, play, bpm > 0 ? bpm : p->bpm);
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    return out ? 0 : 1;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 6) return WriteOne(argv);
    TestParse();
    TestNotes();
    TestMidiFile();
    TestLoops();
    TestTempo();
    TestSong();
    TestStop();
    TestSwitch();
    TestKeyboard();
    if (g_failures) std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    else std::printf("pattern: all checks passed\n");
    return g_failures ? 1 : 0;
}
