#pragma once
// One synth, two plugin formats: the state a CLAP build saves and the component state its VST3
// build saves are mostly the same bytes, the synth's own state. A JUCE VST3 build puts layers
// around it: a VST2 header ("VstW") and a VST2 program or bank ("CcnK") in front when the build
// can replace a VST2 plugin, and JUCE's private data (the bypass, "JUCEPrivateData") at the end.
// Taking the layers off one format's state and putting the other's on lets a preset saved from one
// build apply to the other.

#include <cstdint>
#include <vector>

namespace scc::host
{

/// A state taken apart: head + core + tail is the state, with the sizes in head counting core.
struct StateLayers
{
    std::vector<uint8_t> head;  ///< "VstW" header and the "CcnK" header (empty without them)
    std::vector<uint8_t> core;  ///< the synth's own state
    std::vector<uint8_t> tail;  ///< JUCE's private data, and what follows a VST2 chunk
    bool vst2Chunk = false;     ///< head holds a VST2 program / bank whose sizes count core
    size_t chunkTail = 0;       ///< bytes of tail that are inside the VST2 chunk
    bool Layered() const { return !head.empty() || !tail.empty(); }
};

/// Takes a state apart. A state with no layers it knows comes back as core alone.
StateLayers SplitState(const std::vector<uint8_t>& state);

/// The state with another core in place of like's, the sizes in its head made to fit.
std::vector<uint8_t> JoinState(const StateLayers& like, const std::vector<uint8_t>& core);

/// The component state in a .vstpreset file (its 'Comp' chunk). False if the file has none.
bool VstPresetComponentState(const std::vector<uint8_t>& file, std::vector<uint8_t>& comp);

} // namespace scc::host
