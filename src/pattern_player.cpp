#include "pattern_player.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace scc
{

namespace
{
/// A note with less than this left (a thirty-second) is not struck in its middle.
constexpr int kWorthStriking = kPatternPpq / 8;
/// The song's place may differ by this much from where the pattern is before it counts as a jump.
constexpr double kJumpSeconds = 0.03;

double Wrap(double tick, double length)
{
    const double t = std::fmod(tick, length);
    return t < 0.0 ? t + length : t;
}
} // namespace

PatternPlayer::Loop::Loop(const Pattern& p, const PatternPlay& play)
    : notes(PlayedNotes(p, play)), events(PatternEvents(p, notes)), controllers(MovedControllers(p)), ticks(p.Ticks()), meterNum(p.meterNum),
      meterDen(p.meterDen)
{
}

PatternPlayer::PatternPlayer()
{
    m_user.fill(-1);
    m_sent.fill(-1);
}

void PatternPlayer::Play(Loop& loop)
{
    std::swap(m_loop, loop);
    m_start = true;
    m_change = false;
    m_resync = true;
    m_heard = false;
    m_position = 0.0;
    m_playing = m_loop.ticks > 0;
    m_letGo = !m_playing;
}

void PatternPlayer::Change(Loop& loop)
{
    if (!m_playing) return;
    std::swap(m_loop, loop);
    m_tick = m_loop.ticks > 0 ? Wrap(m_tick, m_loop.ticks) : 0.0;
    m_change = m_lift = true;
    m_playing = m_loop.ticks > 0;
    m_letGo = !m_playing;
}

void PatternPlayer::Stop()
{
    m_playing = false;
    m_letGo = true;
}

int PatternPlayer::Rest(int controller) const
{
    // the user's own wheel or pedal stays where the user has it
    const int user = m_user[size_t(controller)];
    return user >= 0 ? user : ControllerRest(controller);
}

bool PatternPlayer::Send(std::vector<host::MidiEvent>& events, uint32_t time, int status, int a, int b)
{
    if (events.size() >= events.capacity()) return false; // never allocate here
    events.push_back({time, {uint8_t(status), uint8_t(a), uint8_t(b)}});
    return true;
}

bool PatternPlayer::NoteOff(std::vector<host::MidiEvent>& events, uint32_t time, int note)
{
    if (!m_held[size_t(note)]) return true;
    if (!m_keys[size_t(note)] && !Send(events, time, 0x80, note, 0)) return false; // else the user letting go ends it
    m_held.reset(size_t(note));
    return true;
}

bool PatternPlayer::NoteOn(std::vector<host::MidiEvent>& events, uint32_t time, int note, int velocity)
{
    if (!NoteOff(events, time, note) || !Send(events, time, 0x90, note, velocity)) return false;
    m_held.set(size_t(note));
    return true;
}

bool PatternPlayer::Control(std::vector<host::MidiEvent>& events, uint32_t time, int controller, int value)
{
    int& sent = m_sent[size_t(controller)];
    if (sent == value) return true;
    const bool ok = controller == kPitchBend  ? Send(events, time, 0xE0, value & 127, value >> 7)
                    : controller == kPressure ? Send(events, time, 0xD0, value, 0)
                                              : Send(events, time, 0xB0, controller, value);
    if (!ok) return false;
    sent = value;
    m_moved.set(size_t(controller));
    return true;
}

bool PatternPlayer::ReleaseAll(std::vector<host::MidiEvent>& events, const std::bitset<128>& keep)
{
    for (int n = 0; n < 128 && m_held.any(); ++n)
        if (!keep[size_t(n)] && !NoteOff(events, 0, n)) return false;
    return true;
}

bool PatternPlayer::PlaceControls(std::vector<host::MidiEvent>& events, const double* tick)
{
    std::bitset<kControllers> now;
    if (tick)
        for (const int c : m_loop.controllers)
        {
            int value = Rest(c);
            for (const auto& e : m_loop.events)
            {
                if (e.at >= *tick) break;
                if (e.type == PatternEvent::Control && e.number == c) value = e.value;
            }
            if (!Control(events, 0, c, value)) return false;
            now.set(size_t(c));
        }
    for (int c = 0; c < kControllers; ++c)
    {
        if (!m_moved[size_t(c)] || now[size_t(c)]) continue;
        if (!Control(events, 0, c, Rest(c))) return false;
        m_moved.reset(size_t(c));
    }
    return true;
}

void PatternPlayer::Watch(std::vector<host::MidiEvent>& events)
{
    // Every key and controller of the user on the pattern's channel, also while nothing plays: what
    // they hold when the pattern starts counts too.
    size_t kept = 0;
    for (size_t i = 0; i < events.size(); ++i)
    {
        const host::MidiEvent e = events[i];
        const int a = e.data[1] & 127, b = e.data[2] & 127;
        bool drop = false;
        int controller = -1, value = 0;
        switch (e.data[0])
        {
        case 0x90:
            if (b > 0)
            {
                m_keys.set(size_t(a));
                break;
            }
            [[fallthrough]];
        case 0x80:
            drop = m_keys[size_t(a)] && m_held[size_t(a)]; // the pattern plays that key too, and lets it go itself
            m_keys.reset(size_t(a));
            break;
        case 0xB0:
            controller = a, value = b;
            if (a == 120 || a == 123) m_silenced = true; // a DAW that stops: the pattern goes on without it
            break;
        case 0xD0: controller = kPressure, value = a; break;
        case 0xE0: controller = kPitchBend, value = a | (b << 7); break;
        default: break;
        }
        if (controller >= 0) m_user[size_t(controller)] = m_sent[size_t(controller)] = value;
        if (!drop) events[kept++] = e;
    }
    events.resize(kept);
}

void PatternPlayer::Fill(std::vector<host::MidiEvent>& events, uint32_t frames, double rate, host::Transport& transport, bool hasTempo, bool muted)
{
    Watch(events);
    if (!m_playing)
    {
        if (m_resync.exchange(false)) m_sent.fill(-1); // the controllers are sent whatever they were
        if (!m_letGo) return;
        if (ReleaseAll(events, {}) && PlaceControls(events, nullptr)) m_letGo = false;
        return;
    }
    if (frames == 0) return;

    const bool follow = m_follow && hasTempo;
    const double tempo = std::clamp(follow ? transport.tempo : m_bpm.load(), 1.0, 999.0);
    const double perFrame = tempo / 60.0 * kPatternPpq / rate; // ticks
    const double length = m_loop.ticks;
    const bool locked = follow && transport.playing;
    if (std::exchange(m_start, false))
    {
        m_tick = m_beats = 0.0;
        m_frame = 0;
        m_locked = false;
    }

    double from = m_tick; // the block's place in the pattern
    if (locked)
    {
        from = Wrap(transport.songPosBeats * kPatternPpq, length);
        double off = from - m_tick; // by the shorter way round
        if (off > length / 2) off -= length;
        if (off < -length / 2) off += length;
        if (!m_locked || std::abs(off) > kJumpSeconds * tempo / 60.0 * kPatternPpq)
        {
            if (std::abs(off) > 1.0) m_resync = true; // pressed play in the DAW, or the song jumped or looped
            m_tick = from;
        }
        else
            from = m_tick + off; // a small difference: no event twice, none left out
    }
    m_locked = locked;

    if (muted)
    {
        // The synth is between two sounds: nothing is begun, and the pattern goes on unheard.
        ReleaseAll(events, {});
        m_resync = true;
    }
    else if (m_resync || m_change)
    {
        // Everything is let go and what should sound now is struck; after Change only what differs.
        const bool all = m_resync;
        if (all) m_sent.fill(-1), m_lift = true;
        std::bitset<128> sounding;
        const auto sounds = [&](const PatternNote& n) { return n.at < m_tick && n.at + n.length > m_tick + kWorthStriking; };
        if (!all)
            for (const auto& n : m_loop.notes)
                if (n.at < m_tick && n.at + n.length > m_tick) sounding.set(size_t(n.note));
        // Under a pedal the notes let go would sound on in the new key or the new sound: it goes up
        // for a moment, unless it is the user's own.
        bool done = ReleaseAll(events, sounding);
        for (const int pedal : {64, 66})
            if (done && m_lift && m_moved[size_t(pedal)]) done = Control(events, 0, pedal, Rest(pedal));
        if (done) m_lift = false;
        done = done && PlaceControls(events, &m_tick);
        for (size_t i = 0; done && i < m_loop.notes.size() && m_loop.notes[i].at < m_tick; ++i)
            if (const auto& n = m_loop.notes[i]; sounds(n) && !m_held[size_t(n.note)]) done = NoteOn(events, 0, n.note, n.velocity);
        m_next = 0;
        while (m_next < m_loop.events.size() && m_loop.events[m_next].at < m_tick) ++m_next;
        m_resync = false;
        m_change = !done; // no room for all of it: the rest in the next block
    }

    double end = from + frames * perFrame;
    for (;;)
    {
        const bool round = end >= length;
        bool full = false;
        for (; m_next < m_loop.events.size(); ++m_next)
        {
            const PatternEvent& e = m_loop.events[m_next];
            if (!round && e.at >= end) break;
            if (muted) continue;
            const uint32_t time = uint32_t(std::clamp((e.at - from) / perFrame, 0.0, double(frames - 1)));
            const bool ok = e.type == PatternEvent::Off       ? NoteOff(events, time, e.number)
                            : e.type == PatternEvent::Control ? Control(events, time, e.number, e.value)
                                                              : NoteOn(events, time, e.number, e.value);
            if (!ok)
            {
                full = true; // the rest is late by a block
                break;
            }
        }
        if (full || !round) break;
        // The next round begins with the controllers at rest, unless its first moment moves them.
        from -= length;
        end -= length;
        m_next = 0;
        if (muted) continue;
        const uint32_t time = uint32_t(std::clamp(-from / perFrame, 0.0, double(frames - 1)));
        for (const int c : m_loop.controllers)
        {
            bool moved = false;
            for (size_t i = 0; i < m_loop.events.size() && m_loop.events[i].at == 0; ++i)
                moved |= m_loop.events[i].type == PatternEvent::Control && m_loop.events[i].number == c;
            if (!moved) Control(events, time, c, Rest(c));
        }
    }
    m_tick = std::min(end, length - 1e-6);

    if (!locked)
    {
        // the synth's own arpeggios and LFOs run with the pattern
        transport = host::PlayingAt(m_frame, rate, tempo);
        transport.songPosBeats = m_beats;
        transport.timeSigNum = m_loop.meterNum;
        transport.timeSigDenom = m_loop.meterDen;
        transport.FindBar();
    }
    m_frame += frames;
    m_beats += frames * perFrame / kPatternPpq;
    if (std::exchange(m_silenced, false)) m_resync = true;
    m_position = m_tick / length;
    m_heard = true;
}

} // namespace scc
