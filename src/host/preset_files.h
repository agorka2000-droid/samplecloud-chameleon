#pragma once
// How a preset file reaches a plugin, by its kind. Both hosts (CLAP, VST3) first let the plugin
// load the file itself where it can (CLAP preset-load), then turn the file into plugin state.

#include <cstdint>
#include <string>
#include <vector>

namespace scc::host
{

enum class PresetKind
{
    Fxp,           ///< .fxp / .fxb: a VST2 chunk (the state of most frameworks) or a parameter list
    VstPreset,     ///< .vstpreset: component and controller state of a VST3 plugin
    JuceValueTree, ///< a JUCE ValueTree in binary form (Odin 2's .odin): state as XML
    JuceXml,       ///< the XML a JUCE plugin keeps as its state (Monique's .mlprog, RipplerX's .xml)
    ClapState,     ///< .clap-preset: a CLAP plugin's saved state (HostedPlugin::SavePreset)
    Firefly2,      ///< .ff2preset: Firefly Synth 2's patch, its state without the instance's own parts
    Dx7Cartridge,  ///< .syx: a DX7 cartridge, for Dexed (its voice in slot 1)
    Other,         ///< anything else: offered to the plugin as its state
};

PresetKind PresetKindOf(const std::string& utf8Path);

/// For Fxp (chunk), JuceValueTree, JuceXml, Firefly2, Dx7Cartridge, ClapState and Other: the bytes to hand the plugin as
/// its state. For VstPreset: the synth's own state in it, for a CLAP build of the synth (state_layers.h).
/// Two chunks are reshaped on the way: an OB-Xf program (.fxp, a single program where the state wants
/// it inside <program>) and a Firefly Synth 2 patch (the state also needs the theme and GUI fields).
/// False with error when the file cannot become state (a VST2 parameter list, a broken file).
bool PresetToState(PresetKind kind, const std::vector<uint8_t>& file, std::vector<uint8_t>& state, std::string& error);

} // namespace scc::host
