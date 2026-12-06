#pragma once
// What a rendered sound is like, for a language model that cannot listen: levels, the envelope, the
// spectrum of the held note (harmonics, brightness, noisiness), how the brightness moves, and
// pictures of the spectrogram and the spectrum. Chameleon's MCP server returns these for a render;
// scc-render --analyze prints them.

#include "preview_render.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace scc::host
{

/// "C4" for 60, "F#3" for 54.
std::string NoteName(int note);
/// MIDI note from "C4", "f#3", "Bb2" or "60". False when it is neither.
bool ParseNoteName(const std::string& text, int& note);

/// The analysis as JSON (field meanings in the MCP tool's description). notes: what was played,
/// for the expected pitch and the windows; may be empty.
nlohmann::json AnalyzeSound(const std::vector<float>& l, const std::vector<float>& r, int rate, const std::vector<Note>& notes);

/// Spectrogram PNG: time to the right, log frequency up (20 Hz .. 20 kHz), level as color from
/// black (90 dB under the loudest point) through purple and orange to white. Faint horizontal
/// lines at every C (C1 = 32.7 Hz .. C9), faint vertical lines every 0.5 s.
std::vector<uint8_t> SpectrogramPng(const std::vector<float>& l, const std::vector<float>& r, int rate, int width = 768, int height = 384);

/// Spectrum PNG of the stretch [from, to) seconds: log frequency to the right (20 Hz .. 20 kHz),
/// level up (0 dB = the strongest component, -100 dB at the bottom). Grid: every C, every 10 dB.
/// expectedHz > 0 marks its harmonics with orange ticks in a strip above the plot (the
/// fundamental's tick is the tallest).
std::vector<uint8_t> SpectrumPng(const std::vector<float>& l, const std::vector<float>& r, int rate, double from, double to,
                                 double expectedHz, int width = 768, int height = 320);

} // namespace scc::host
