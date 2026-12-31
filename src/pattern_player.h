#pragma once
// PatternPlayer: loops a pattern into the synth of this instance, mixed with what the DAW sends, and
// leaves nothing behind: whatever stops or moves it, each note it began is let go, and the
// controllers it moved go back to rest (All Notes Off alone would leave notes under a held pedal).
//
// The place in the pattern follows the DAW's song while that runs and the tempo is the DAW's, so the
// pattern is in time with the project; else it runs by itself, at the DAW's tempo or at one given.
//
// The keyboard goes on: a key the user holds is not let go by the pattern, a note of the pattern is
// not cut by the user letting go of the same key.
//
// Threads: Play, Change and Stop under ChameleonPlugin::m_audioMutex on the main thread, Fill under
// it on the audio thread. Resync, SetTempo, Playing and Position: any thread.

#include "host/hosted_plugin.h"
#include "pattern.h"

#include <array>
#include <atomic>
#include <bitset>
#include <vector>

namespace scc
{

class PatternPlayer
{
public:
    /// What to play, made outside the lock.
    struct Loop
    {
        std::vector<PatternNote> notes;   ///< as they are played
        std::vector<PatternEvent> events; ///< one round of them and the controllers
        std::vector<int> controllers;     ///< the ones it moves
        int ticks = 0;
        int meterNum = 4, meterDen = 4;
        Loop() = default;
        Loop(const Pattern& p, const PatternPlay& play);
    };

    PatternPlayer();

    /// Plays loop from its start (in time with a running song: from the song's place). It has the one
    /// before after the call, to be freed outside the lock.
    void Play(Loop& loop);
    /// Takes loop in place of the one that plays without losing the place: another key or roll.
    void Change(Loop& loop);
    /// Lets everything go at the next Fill.
    void Stop();
    /// The synth forgot what it was playing (another synth, another preset, a restart): at the next
    /// Fill the notes that should sound are struck again.
    void Resync() { m_resync = true; }

    /// bpm: the tempo; followDaw: the DAW's instead, when it gives one.
    void SetTempo(double bpm, bool followDaw)
    {
        m_bpm = bpm;
        m_follow = followDaw;
    }

    /// Audio thread, every block. events: what the DAW sent, in time order; the pattern's are added
    /// behind them (never beyond the capacity: what has no room comes in the next block) and the
    /// user's note-offs that would cut a note of the pattern are taken out. hasTempo: transport.tempo
    /// is the DAW's. muted: the synth is not to begin notes now. While the pattern runs by itself
    /// transport becomes its own.
    void Fill(std::vector<host::MidiEvent>& events, uint32_t frames, double rate, host::Transport& transport, bool hasTempo, bool muted);

    bool Playing() const { return m_playing; }
    /// Something of it is still to be let go.
    bool LettingGo() const { return m_letGo; }
    /// 0..1 through the pattern.
    double Position() const { return m_position; }
    /// It has played since Play: false while the DAW does not run the plugin.
    bool Heard() const { return m_heard; }

private:
    void Watch(std::vector<host::MidiEvent>& events);
    bool Send(std::vector<host::MidiEvent>& events, uint32_t time, int status, int a, int b);
    bool NoteOff(std::vector<host::MidiEvent>& events, uint32_t time, int note);
    bool NoteOn(std::vector<host::MidiEvent>& events, uint32_t time, int note, int velocity);
    bool Control(std::vector<host::MidiEvent>& events, uint32_t time, int controller, int value);
    bool ReleaseAll(std::vector<host::MidiEvent>& events, const std::bitset<128>& keep);
    /// The controllers to where they stand at tick (rest when null: nothing plays).
    bool PlaceControls(std::vector<host::MidiEvent>& events, const double* tick);
    int Rest(int controller) const;

    Loop m_loop;
    size_t m_next = 0;    ///< the event to play next
    double m_tick = 0.0;  ///< where the next block starts
    double m_beats = 0.0; ///< since Play, for the synth's transport
    int64_t m_frame = 0;
    bool m_locked = false; ///< the last block followed the song
    bool m_start = false;  ///< Play: from the start, not from where the last one was

    std::bitset<128> m_held; ///< by the pattern
    std::bitset<128> m_keys; ///< by the user (channel 1, where the pattern plays)
    std::array<int, kControllers> m_user; ///< where the user's own controllers stand; -1: never moved
    std::array<int, kControllers> m_sent; ///< what the synth has; -1: not known
    std::bitset<kControllers> m_moved;    ///< by the pattern

    std::atomic<bool> m_resync{false};
    bool m_silenced = false; ///< All Notes Off came from the DAW: Resync at the next block
    bool m_lift = false;   ///< the pedal is still to go up for that
    bool m_change = false; ///< Change: only what differs is let go and struck
    std::atomic<bool> m_letGo{false};
    std::atomic<bool> m_playing{false};
    std::atomic<bool> m_heard{false};
    std::atomic<double> m_position{0.0};
    std::atomic<double> m_bpm{120.0};
    std::atomic<bool> m_follow{true};
};

} // namespace scc
