#pragma once
// A MIDI pattern of sample.cloud: up to 16 bars of notes and controllers without a sound. The rules
// (held chords, rolls, what comes at one moment, where a controller rests) are those of the site
// (SampleCloud packages/core/src/pattern.ts), so a pattern plays and is written to a file the same
// here as there. No audio and no window: tools/pattern_test.cpp.

#include "host/preview_render.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace scc
{

constexpr int kPatternPpq = 480; ///< ticks in a quarter note
/// Controllers 0-127 are MIDI's own, these two are numbered as in VST3.
constexpr int kPressure = 128, kPitchBend = 129;
constexpr int kControllers = 130;

struct PatternNote
{
    int at = 0, length = 1; ///< ticks
    int note = 60, velocity = 100;
};
struct PatternControl
{
    int at = 0;
    int controller = 1;
    int value = 0; ///< 0-127; pitch bend 0-16383
};

struct Pattern
{
    std::string id, name;
    std::string role; ///< "chords", "bass", "arp", "melody", "drums"; empty: not said
    bool held = false; ///< mode "chords": each chord sounds until the next one, whatever length is written
    std::vector<std::string> genres, tags, controllers;
    double bpm = 120.0;
    int bars = 1;
    int meterNum = 4, meterDen = 4;
    int tonic = -1; ///< 0 = C; -1: no key (drums)
    std::string scale;
    std::string chords; ///< "Dm9 - G13 - Cmaj9" in the key as written
    int voices = 0;
    std::string timing; ///< "straight", "swing", "triplets", "played"
    int swingGrid = 0, swingPercent = 0;
    bool rolled = false; ///< held chords struck note after note
    std::vector<PatternNote> notes;       ///< by time, then pitch
    std::vector<PatternControl> controls; ///< by time
    std::vector<int> chordStarts;         ///< held: where each chord begins

    int BarTicks() const { return meterNum * 4 * kPatternPpq / meterDen; }
    int Ticks() const { return bars * BarTicks(); }
};

/// A pattern as GET /v1/patterns gives it, every value brought into its range; none when it has no notes.
std::optional<Pattern> ParsePattern(const nlohmann::json& j);
/// The same as JSON, for the project.
nlohmann::json PatternToJson(const Pattern& p);
/// A pattern from notes in seconds, in 4/4 (upload-config "sequences": the user's own patterns come
/// that way). Its length is the bars its notes reach into. None when that is over 16 bars.
std::optional<Pattern> PatternFromNotes(const std::string& id, const std::string& name, const std::vector<host::Note>& notes, double bpm);

/// How it is played.
struct PatternPlay
{
    int transpose = 0; ///< semitones
    double roll = 1.0; ///< rolled chords: how long the roll takes against the one written; 0 strikes the chord at once
};
constexpr double kMaxRoll = 4.0;

/// The notes as they are played: moved in pitch, a roll at its speed, chords held.
std::vector<PatternNote> PlayedNotes(const Pattern& p, const PatternPlay& play);

struct PatternEvent
{
    enum Type : uint8_t
    {
        Off, ///< at one moment the note-offs come first, then the controllers, then the note-ons
        Control,
        On,
    };
    int at = 0;
    Type type = On;
    uint8_t number = 0; ///< the note or the controller
    uint16_t value = 0; ///< the velocity or the controller's value
};
/// One round of the pattern, in order.
std::vector<PatternEvent> PatternEvents(const Pattern& p, const std::vector<PatternNote>& played);

/// Where a controller stands when nothing moves it; -1: a pattern does not keep that one.
int ControllerRest(int controller);
/// The controllers the pattern moves.
std::vector<int> MovedControllers(const Pattern& p);

/// A standard MIDI file of exactly the pattern's bars at bpm; drums on channel 10.
std::vector<uint8_t> WriteMidiFile(const Pattern& p, const PatternPlay& play, double bpm);

/// Writes the .mid a pattern is dragged out as into Chameleon's folder and returns its path (UTF-8),
/// named by the pattern, the key and the tempo. A file that is there and differs stays: a DAW may
/// have it in a project. Empty with error set when it cannot. folder: UTF-8.
std::string WritePatternFileIn(const std::string& folder, const Pattern& p, const PatternPlay& play, double bpm, const std::string& key, std::string& error);

/// "Eb major", "C# minor", "C dorian"; empty without a key.
std::string KeyName(int tonic, const std::string& scale);
/// Semitones from one tonic to another by the shorter way: -5 to 6.
int KeyShift(int from, int to);
/// The pattern's chord names moved by semitones, written for the new key.
std::string TransposedChords(const Pattern& p, int semitones);

} // namespace scc
