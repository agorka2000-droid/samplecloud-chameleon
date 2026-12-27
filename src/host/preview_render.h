#pragma once
// The catalog's preview phrase, played into a hosted plugin: the same notes, release tail and fade
// as SampleCloud's Surge service (SampleCloud deploy/surge/server.py). scc-render renders the
// catalog's previews with it, Chameleon the preview of a preset a user uploads.

#include "hosted_plugin.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace scc::host
{

/// The phrases: "arp-chord", "chord", "bass", "hits", and "note" (one note at the root held 3 s: the
/// timbre alone, which the catalog keeps beside each preset's preview).
bool IsPreviewPhrase(const std::string& phrase);

/// One note to play: seconds from the start, MIDI note (60 = C4), velocity 1..127.
struct Note
{
    double start = 0.0, length = 0.5;
    int note = 60;
    int velocity = 100;
};

/// A note-on or note-off, t seconds from the start.
struct NoteEvent
{
    double t = 0.0;
    int note = 60;
    bool on = false;
    int velocity = 0;
};

/// The note-ons and note-offs of notes in time order, an off before an on at the same moment so that
/// a repeated note is struck again; lastOff: when the last note ends.
std::vector<NoteEvent> NoteEvents(const std::vector<Note>& notes, double& lastOff);

/// The notes of a preview phrase at root.
std::vector<Note> PhraseNotes(const std::string& phrase, int root);

/// A peak under this (-80 dBFS) means the preset made no sound on the phrase.
constexpr double kPreviewSilentPeak = 1e-4;

struct PhraseResult
{
    std::vector<float> l, r;
    double peak = 0, rms = 0;
    bool faded = false; ///< the tail still sounded after 2 s and was faded out
    int nonFinite = 0;  ///< NaN / inf samples the plugin made (set to 0)
};

/// Plays the phrase on an active, processing plugin (StartProcessing already called) from the
/// calling thread, then the release tail in 0.1 s pieces until it is quiet (55 dB under the loudest
/// 0.1 s of the phrase, or under -70 dBFS) or 2 s have passed; a tail still sounding then is faded
/// out over 0.5 s. pump (may be empty) runs every 8 blocks: the plugin's main-thread work when the
/// caller is the main thread. cancel (may be null) stops early with what was rendered.
PhraseResult RenderPhrase(HostedPlugin& plugin, const std::string& phrase, int root, int rate, int block,
                          const std::function<void()>& pump, const std::atomic<bool>* cancel = nullptr);

/// RenderPhrase with any notes: plays them, then the release tail (up to tailMax seconds) as
/// RenderPhrase does. tempo: what the plugin hears from the transport (its arpeggiator, synced LFOs).
PhraseResult RenderNotes(HostedPlugin& plugin, const std::vector<Note>& notes, int rate, int block,
                         const std::function<void()>& pump, const std::atomic<bool>* cancel = nullptr, double tailMax = 2.0,
                         double tempo = 120.0);

/// A stereo 32-bit float WAV file.
std::vector<uint8_t> WavFloat32(const std::vector<float>& l, const std::vector<float>& r, int rate);

} // namespace scc::host
