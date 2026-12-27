#pragma once
// Audition: plays a few notes into the synth of this instance, mixed with what the DAW sends: the
// upload form's Listen, which plays what the preview will be rendered from.
//
// Threads: Start, Stop and Fill are called under ChameleonPlugin::m_audioMutex (Fill on the audio
// thread, the others on the main thread); Playing and Position are for any thread.

#include "host/hosted_plugin.h"
#include "host/preview_render.h"

#include <atomic>
#include <bitset>
#include <vector>

namespace scc
{

class Audition
{
public:
    /// What to play, made outside the lock: the note-ons and note-offs, and how long it all takes
    /// with the release tail.
    struct Take
    {
        std::vector<host::NoteEvent> events;
        double seconds = 0.0;
        double tempo = 120.0;
        Take() = default;
        Take(const std::vector<host::Note>& notes, double bpm, double tail);
    };

    /// Plays take from its start; one that was playing ends. take has the old one after the call, to
    /// be freed outside the lock.
    void Start(Take& take);
    /// Lets the held notes go at the next Fill.
    void Stop();

    /// Audio thread: adds the notes of the next frames to events (never beyond its capacity) and, while
    /// it plays, gives the transport the offline render would: from the start, at its tempo. False when
    /// nothing plays: transport is left alone.
    bool Fill(std::vector<host::MidiEvent>& events, uint32_t frames, double rate, host::Transport& transport);

    bool Playing() const { return m_playing; }
    /// Seconds played; stays 0 while the DAW does not run the plugin.
    double Position() const { return m_position; }

private:
    void Release(std::vector<host::MidiEvent>& events);

    Take m_take;
    size_t m_next = 0; ///< the event to play next
    int64_t m_frame = 0;
    std::bitset<128> m_held;
    bool m_release = false; ///< let go what the take before left held
    std::atomic<bool> m_playing{false};
    std::atomic<double> m_position{0.0};
};

} // namespace scc
