#include "audition.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace scc
{

Audition::Take::Take(const std::vector<host::Note>& notes, double bpm, double tail) : tempo(bpm)
{
    double lastOff = 0.0;
    events = host::NoteEvents(notes, lastOff);
    seconds = lastOff + std::max(0.0, tail);
}

void Audition::Start(Take& take)
{
    std::swap(m_take, take);
    m_next = 0;
    m_frame = 0;
    m_release = true;
    m_position = 0.0;
    m_playing = !m_take.events.empty();
}

void Audition::Stop()
{
    m_release = true;
    m_playing = false;
}

void Audition::Release(std::vector<host::MidiEvent>& events)
{
    for (size_t key = 0; key < m_held.size() && m_held.any(); ++key)
    {
        if (!m_held[key]) continue;
        if (events.size() >= events.capacity()) return; // the rest in the next block
        events.push_back({0, {0x80, uint8_t(key), 0}});
        m_held.reset(key);
    }
    m_release = m_held.any();
}

bool Audition::Fill(std::vector<host::MidiEvent>& events, uint32_t frames, double rate, host::Transport& transport)
{
    if (m_release) Release(events);
    if (!m_playing || m_release) return false;
    for (; m_next < m_take.events.size() && events.size() < events.capacity(); ++m_next)
    {
        const host::NoteEvent& e = m_take.events[m_next];
        const int64_t at = int64_t(std::llround(e.t * rate));
        if (at >= m_frame + frames) break;
        events.push_back({uint32_t(std::max<int64_t>(0, at - m_frame)), {uint8_t(e.on ? 0x90 : 0x80), uint8_t(e.note), uint8_t(e.on ? e.velocity : 0)}});
        m_held.set(size_t(e.note), e.on);
    }
    transport = host::PlayingAt(m_frame, rate, m_take.tempo);
    m_frame += frames;
    m_position = double(m_frame) / rate;
    if (m_next == m_take.events.size() && double(m_frame) >= m_take.seconds * rate) m_playing = false;
    return true;
}

} // namespace scc
