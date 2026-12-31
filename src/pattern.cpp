#include "pattern.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <utility>

namespace scc
{

namespace
{
constexpr int kMaxBars = 16;
constexpr size_t kMaxNotes = 4096, kMaxControls = 8192;
/// A chord is let go this long before the next one, so a note both share is struck anew.
constexpr int kBreath = 10;

std::string Str(const nlohmann::json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

double Num(const nlohmann::json& j, const char* key, double fallback)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}

int Int(const nlohmann::json& j, const char* key, int fallback) { return int(std::clamp(Num(j, key, fallback), -1e9, 1e9)); }

std::vector<std::string> Strs(const nlohmann::json& j, const char* key)
{
    std::vector<std::string> out;
    if (const auto it = j.find(key); it != j.end() && it->is_array())
        for (const auto& x : *it)
            if (x.is_string()) out.push_back(x.get<std::string>());
    return out;
}

/// A row of numbers, [at, length, note, velocity] or [at, controller, value], rounded.
template <size_t N>
bool Row(const nlohmann::json& x, std::array<int, N>& out)
{
    if (!x.is_array() || x.size() < N) return false;
    for (size_t i = 0; i < N; ++i)
    {
        if (!x[i].is_number()) return false;
        out[i] = int(std::lround(std::clamp(x[i].get<double>(), -1e9, 1e9)));
    }
    return true;
}

/// Notes in order inside the bars, no two at once on one key; only controllers a pattern keeps, and
/// no event that repeats the value before it.
void Tidy(Pattern& p)
{
    const int end = p.Ticks();
    std::map<std::pair<int, int>, PatternNote> at;
    for (PatternNote n : p.notes)
    {
        if (n.at < 0 || n.at >= end || n.note < 0 || n.note > 127) continue;
        n.length = std::clamp(n.length, 1, end - n.at);
        n.velocity = std::clamp(n.velocity, 1, 127);
        at[{n.at, n.note}] = n;
    }
    p.notes.clear();
    std::array<int, 128> last;
    last.fill(-1);
    for (const auto& [key, n] : at)
    {
        if (p.notes.size() == kMaxNotes) break;
        int& before = last[size_t(n.note)];
        if (before >= 0) p.notes[size_t(before)].length = std::min(p.notes[size_t(before)].length, n.at - p.notes[size_t(before)].at);
        before = int(p.notes.size());
        p.notes.push_back(n);
    }

    std::stable_sort(p.controls.begin(), p.controls.end(), [](const PatternControl& a, const PatternControl& b) { return a.at < b.at; });
    std::array<int, kControllers> now;
    for (int c = 0; c < kControllers; ++c) now[size_t(c)] = ControllerRest(c);
    std::vector<PatternControl> controls;
    for (PatternControl c : p.controls)
    {
        if (c.at < 0 || c.at >= end || ControllerRest(c.controller) < 0) continue;
        c.value = std::clamp(c.value, 0, c.controller == kPitchBend ? 16383 : 127);
        if (std::exchange(now[size_t(c.controller)], c.value) == c.value) continue;
        controls.push_back(c);
        if (controls.size() == kMaxControls) break;
    }
    p.controls = std::move(controls);

    // a chord begins with a note
    std::sort(p.chordStarts.begin(), p.chordStarts.end());
    p.chordStarts.erase(std::unique(p.chordStarts.begin(), p.chordStarts.end()), p.chordStarts.end());
    p.chordStarts.erase(std::remove_if(p.chordStarts.begin(), p.chordStarts.end(),
                                       [&](int t) { return std::none_of(p.notes.begin(), p.notes.end(), [&](const PatternNote& n) { return n.at == t; }); }),
                        p.chordStarts.end());
    if (!p.held)
        p.chordStarts.clear();
    else if (!p.notes.empty() && (p.chordStarts.empty() || p.chordStarts.front() != p.notes.front().at))
        p.chordStarts.insert(p.chordStarts.begin(), p.notes.front().at);
}

bool ValidMeter(int num, int den) { return num >= 1 && num <= 16 && (den == 2 || den == 4 || den == 8 || den == 16); }

/// Semitones up to the major key of the same notes, which says whether a key is written with flats.
int RelativeMajor(const std::string& scale)
{
    static constexpr std::pair<const char*, int> kScales[] = {{"major", 0},    {"minor", 3},  {"dorian", 10}, {"phrygian", 8},
                                                              {"lydian", 7}, {"mixolydian", 5}, {"locrian", 1}};
    for (const auto& [name, up] : kScales)
        if (scale == name) return up;
    return 0;
}

const char* NoteName(int pc, int tonic, const std::string& scale)
{
    static constexpr const char* kSharps[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    static constexpr const char* kFlats[] = {"C", "Db", "D", "Eb", "E", "F", "Gb", "G", "Ab", "A", "Bb", "B"};
    const int major = tonic < 0 ? 0 : (tonic + RelativeMajor(scale)) % 12;
    const bool flats = major == 0 || major == 1 || major == 3 || major == 5 || major == 6 || major == 8 || major == 10;
    return (flats ? kFlats : kSharps)[((pc % 12) + 12) % 12];
}
} // namespace

int ControllerRest(int controller)
{
    switch (controller)
    {
    case 1:         // mod wheel
    case 2:         // breath
    case 64:        // the three pedals
    case 66:
    case 67:
    case kPressure: return 0;
    case 11: return 127; // expression
    case 74: return 64;  // brightness
    case kPitchBend: return 8192;
    default: return -1;
    }
}

std::optional<Pattern> ParsePattern(const nlohmann::json& j)
{
    if (!j.is_object()) return std::nullopt;
    const auto data = j.find("data");
    if (data == j.end() || !data->is_object()) return std::nullopt;
    if (Int(*data, "ppq", kPatternPpq) != kPatternPpq) return std::nullopt; // no such pattern today
    Pattern p;
    p.id = Str(j, "id");
    p.name = Str(j, "name");
    p.role = Str(j, "role");
    p.held = Str(j, "mode") == "chords";
    p.genres = Strs(j, "genres");
    p.tags = Strs(j, "tags");
    p.controllers = Strs(j, "controllers");
    p.bpm = std::clamp(Num(j, "bpm", 120.0), 20.0, 300.0);
    p.bars = std::clamp(Int(j, "bars", 1), 1, kMaxBars);
    std::array<int, 2> meter{4, 4};
    if (const auto it = j.find("meter"); it != j.end() && Row(*it, meter) && ValidMeter(meter[0], meter[1])) p.meterNum = meter[0], p.meterDen = meter[1];
    if (const auto key = j.find("key"); key != j.end() && key->is_object())
    {
        const int tonic = Int(*key, "tonic", -1);
        if (tonic >= 0 && tonic < 12) p.tonic = tonic, p.scale = Str(*key, "scale");
    }
    p.chords = Str(j, "chords");
    p.voices = Int(j, "voices", 0);
    p.timing = Str(j, "timing");
    if (const auto swing = j.find("swing"); swing != j.end() && swing->is_object())
    {
        p.swingGrid = Int(*swing, "grid", 0);
        p.swingPercent = Int(*swing, "percent", 0);
    }
    if (const auto it = j.find("rolled"); it != j.end() && it->is_boolean()) p.rolled = p.held && it->get<bool>();

    if (const auto it = data->find("notes"); it != data->end() && it->is_array())
        for (const auto& x : *it)
            if (std::array<int, 4> n; Row(x, n)) p.notes.push_back({n[0], n[1], n[2], n[3]});
    if (const auto it = data->find("controls"); it != data->end() && it->is_array())
        for (const auto& x : *it)
            if (std::array<int, 3> c; Row(x, c)) p.controls.push_back({c[0], c[1], c[2]});
    if (const auto it = data->find("chords"); it != data->end() && it->is_array())
        for (const auto& x : *it)
            if (x.is_number_integer()) p.chordStarts.push_back(x.get<int>());
    Tidy(p);
    if (p.id.empty() || p.notes.empty()) return std::nullopt;
    return p;
}

nlohmann::json PatternToJson(const Pattern& p)
{
    nlohmann::json notes = nlohmann::json::array(), controls = nlohmann::json::array();
    for (const auto& n : p.notes) notes.push_back({n.at, n.length, n.note, n.velocity});
    for (const auto& c : p.controls) controls.push_back({c.at, c.controller, c.value});
    nlohmann::json j = {{"id", p.id},
                        {"name", p.name},
                        {"role", p.role},
                        {"mode", p.held ? "chords" : "phrase"},
                        {"genres", p.genres},
                        {"tags", p.tags},
                        {"controllers", p.controllers},
                        {"bpm", p.bpm},
                        {"bars", p.bars},
                        {"meter", {p.meterNum, p.meterDen}},
                        {"chords", p.chords},
                        {"voices", p.voices},
                        {"timing", p.timing},
                        {"rolled", p.rolled},
                        {"data", {{"ppq", kPatternPpq}, {"notes", notes}, {"controls", controls}, {"chords", p.chordStarts}}}};
    if (p.tonic >= 0) j["key"] = {{"tonic", p.tonic}, {"scale", p.scale}};
    if (p.swingGrid) j["swing"] = {{"grid", p.swingGrid}, {"percent", p.swingPercent}};
    return j;
}

std::optional<Pattern> PatternFromNotes(const std::string& id, const std::string& name, const std::vector<host::Note>& notes, double bpm)
{
    if (id.empty() || notes.empty() || !(bpm >= 20.0 && bpm <= 400.0)) return std::nullopt;
    Pattern p;
    p.id = id;
    p.name = name;
    p.bpm = bpm;
    const double ticks = bpm / 60.0 * kPatternPpq;
    int end = 1;
    for (const auto& n : notes)
    {
        PatternNote x;
        x.at = int(std::lround(n.start * ticks));
        x.length = std::max(1, int(std::lround((n.start + n.length) * ticks)) - x.at);
        x.note = n.note;
        x.velocity = n.velocity;
        end = std::max(end, x.at + x.length);
        p.notes.push_back(x);
    }
    // a hair over the bar line is a rounded number or a late finger, not another bar
    const int bar = p.BarTicks();
    p.bars = std::max(1, (end - kPatternPpq / 16 + bar - 1) / bar);
    if (p.bars > kMaxBars) return std::nullopt;
    Tidy(p);
    if (p.notes.empty()) return std::nullopt;
    return p;
}

std::vector<PatternNote> PlayedNotes(const Pattern& p, const PatternPlay& play)
{
    const int end = p.Ticks();
    const double speed = std::clamp(play.roll, 0.0, kMaxRoll);
    std::vector<PatternNote> out;
    out.reserve(p.notes.size());
    size_t i = 0;
    for (PatternNote n : p.notes)
    {
        const int note = n.note + play.transpose;
        if (p.held)
            while (i + 1 < p.chordStarts.size() && p.chordStarts[i + 1] <= n.at) ++i;
        if (note < 0 || note > 127) continue;
        n.note = note;
        if (p.held)
        {
            const bool last = i + 1 >= p.chordStarts.size();
            const int start = i < p.chordStarts.size() ? p.chordStarts[i] : 0;
            const int stop = last ? end : p.chordStarts[i + 1] - kBreath;
            // however slow the roll, its last note still gets a sixteenth before the next chord
            n.at = int(std::floor(std::min(start + (n.at - start) * speed, double(std::max(start, stop - kPatternPpq / 4))) + 0.5));
            n.length = std::max(1, stop - n.at);
        }
        out.push_back(n);
    }
    return out;
}

std::vector<PatternEvent> PatternEvents(const Pattern& p, const std::vector<PatternNote>& played)
{
    std::vector<PatternEvent> out;
    out.reserve(p.controls.size() + played.size() * 2);
    for (const auto& c : p.controls) out.push_back({c.at, PatternEvent::Control, uint8_t(c.controller), uint16_t(c.value)});
    for (const auto& n : played)
    {
        out.push_back({n.at, PatternEvent::On, uint8_t(n.note), uint16_t(n.velocity)});
        out.push_back({n.at + n.length, PatternEvent::Off, uint8_t(n.note), 0});
    }
    std::stable_sort(out.begin(), out.end(), [](const PatternEvent& a, const PatternEvent& b) {
        if (a.at != b.at) return a.at < b.at;
        if (a.type != b.type) return a.type < b.type;
        return a.type != PatternEvent::Control && a.number < b.number;
    });
    return out;
}

std::vector<int> MovedControllers(const Pattern& p)
{
    std::vector<int> out;
    for (const auto& c : p.controls)
        if (std::find(out.begin(), out.end(), c.controller) == out.end()) out.push_back(c.controller);
    return out;
}

std::vector<uint8_t> WriteMidiFile(const Pattern& p, const PatternPlay& play, double bpm)
{
    const uint8_t channel = p.role == "drums" ? 9 : 0;
    std::vector<uint8_t> track;
    const auto big = [](std::vector<uint8_t>& out, uint32_t v, int bytes) {
        for (int i = bytes - 1; i >= 0; --i) out.push_back(uint8_t(v >> (8 * i)));
    };
    const auto length = [&](uint32_t v) {
        uint8_t bytes[5];
        int n = 0;
        do bytes[n++] = uint8_t(v & 127);
        while (v >>= 7);
        while (n--) track.push_back(uint8_t(bytes[n] | (n ? 128 : 0)));
    };
    int now = 0;
    const auto put = [&](int at, std::initializer_list<int> bytes) {
        length(uint32_t(at - now));
        now = at;
        for (const int b : bytes) track.push_back(uint8_t(b));
    };
    const auto control = [&](int at, int number, int value) {
        if (number == kPitchBend) put(at, {0xE0 | channel, value & 127, value >> 7});
        else if (number == kPressure) put(at, {0xD0 | channel, value});
        else put(at, {0xB0 | channel, number, value});
    };

    std::string title = p.name.substr(0, 120);
    while (!title.empty() && title.size() < p.name.size() && (uint8_t(p.name[title.size()]) & 0xC0) == 0x80) title.pop_back(); // not half a letter
    put(0, {0xFF, 0x03});
    length(uint32_t(title.size()));
    track.insert(track.end(), title.begin(), title.end());
    const uint32_t tempo = uint32_t(std::lround(60e6 / std::clamp(bpm, 20.0, 999.0)));
    put(0, {0xFF, 0x51, 3, int(tempo >> 16), int((tempo >> 8) & 255), int(tempo & 255)});
    int den = 0;
    while ((1 << den) < p.meterDen) ++den;
    put(0, {0xFF, 0x58, 4, p.meterNum, den, 24, 8});

    const int end = p.Ticks();
    for (const auto& e : PatternEvents(p, PlayedNotes(p, play)))
    {
        const int at = std::min(e.at, end);
        if (e.type == PatternEvent::Control) control(at, e.number, e.value);
        else put(at, {(e.type == PatternEvent::On ? 0x90 : 0x80) | channel, e.number, e.value});
    }
    // the clip leaves nothing behind: a pedal down or a bent pitch is put back at its end
    for (const int c : MovedControllers(p)) control(end, c, ControllerRest(c));
    put(end, {0xFF, 0x2F, 0});

    std::vector<uint8_t> out = {'M', 'T', 'h', 'd'};
    big(out, 6, 4);
    big(out, 0, 2);
    big(out, 1, 2);
    big(out, uint32_t(kPatternPpq), 2);
    for (const char c : {'M', 'T', 'r', 'k'}) out.push_back(uint8_t(c));
    big(out, uint32_t(track.size()), 4);
    out.insert(out.end(), track.begin(), track.end());
    return out;
}

std::string WritePatternFileIn(const std::string& folder, const Pattern& p, const PatternPlay& play, double bpm, const std::string& key, std::string& error)
{
    namespace fs = std::filesystem;
    const auto bytes = WriteMidiFile(p, play, bpm);
    char tempo[32];
    std::snprintf(tempo, sizeof tempo, std::abs(bpm - std::round(bpm)) < 0.005 ? "%.0f BPM" : "%.2f BPM", bpm);
    std::string base;
    for (const char c : p.name.substr(0, 100)) base += (std::strchr("<>:\"/\\|?*", c) || uint8_t(c) < 32) ? '_' : c;
    while (!base.empty() && base.size() < p.name.size() && (uint8_t(p.name[base.size()]) & 0xC0) == 0x80) base.pop_back(); // not half a letter
    if (base.empty()) base = "Pattern";
    base += (key.empty() ? "" : " - " + key) + " - " + tempo;
    std::error_code ec;
    const fs::path dir = fs::u8path(folder);
    fs::create_directories(dir, ec);
    for (int n = 1; n < 100; ++n)
    {
        const fs::path path = dir / fs::u8path(base + (n > 1 ? " (" + std::to_string(n) + ")" : "") + ".mid");
        if (fs::exists(path, ec))
        {
            std::ifstream in(path, std::ios::binary);
            const std::vector<uint8_t> there{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            if (there == bytes) return path.u8string();
            continue;
        }
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        out.close();
        if (out) return path.u8string();
        break;
    }
    error = "Could not write the MIDI file into " + folder;
    return {};
}

std::string KeyName(int tonic, const std::string& scale)
{
    if (tonic < 0) return {};
    return std::string(NoteName(tonic, tonic, scale)) + (scale.empty() ? "" : " ") + scale;
}

int KeyShift(int from, int to)
{
    const int up = (((to - from) % 12) + 12) % 12;
    return up > 6 ? up - 12 : up;
}

std::string TransposedChords(const Pattern& p, int semitones)
{
    if (semitones % 12 == 0) return p.chords;
    const int tonic = p.tonic < 0 ? -1 : (((p.tonic + semitones) % 12) + 12) % 12;
    std::string out;
    // a note name stands at the start of a chord and after its slash; the 9 of a 6/9 is none
    bool name = true;
    for (size_t i = 0; i < p.chords.size(); ++i)
    {
        const char c = p.chords[i];
        static constexpr int kPitch[] = {9, 11, 0, 2, 4, 5, 7}; // A to G
        if (name && c >= 'A' && c <= 'G')
        {
            int pc = kPitch[c - 'A'];
            if (i + 1 < p.chords.size() && (p.chords[i + 1] == '#' || p.chords[i + 1] == 'b')) pc += p.chords[++i] == '#' ? 1 : -1;
            out += NoteName(pc + semitones, tonic, p.scale);
            name = false;
            continue;
        }
        out += c;
        name = c == ' ' || c == '/';
    }
    return out;
}

} // namespace scc
