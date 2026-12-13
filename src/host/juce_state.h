#pragma once
// Presets of JUCE plugins that keep a ValueTree: the preset file is the tree in JUCE's binary form
// (ValueTree::writeToStream; Odin 2's .odin), while the plugin's state, as a host saves and restores
// it, is the same tree as XML in AudioProcessor::copyXmlToBinary form. This turns the first into the
// second, so that a host can apply such a preset by setting the plugin's state.

#include <cstdint>
#include <string>
#include <vector>

namespace scc::host
{

/// Parses a binary ValueTree and writes it as XML text (JUCE's ValueTree::createXml layout).
bool ValueTreeBinaryToXml(const std::vector<uint8_t>& in, std::string& xml, std::string& error);

/// The state block of AudioProcessor::copyXmlToBinary: magic "VC2!", length, the XML, a NUL.
std::vector<uint8_t> XmlToJuceStateBlock(const std::string& xml);

/// A DX7 cartridge (.syx, 32 voices) as Dexed's state: the cartridge, with slot 1 as the current
/// program (sample.cloud keeps each Dexed preset as a cartridge with its voice in slot 1). False with error for anything but a 32-voice cartridge.
bool Dx7CartridgeToDexedState(const std::vector<uint8_t>& syx, std::vector<uint8_t>& state, std::string& error);

} // namespace scc::host
