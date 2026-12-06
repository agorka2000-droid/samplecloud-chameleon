#include "preset_files.h"

#include "fxp.h"
#include "juce_state.h"

#include <filesystem>

namespace scc::host
{

PresetKind PresetKindOf(const std::string& utf8Path)
{
    std::string ext = std::filesystem::u8path(utf8Path).extension().u8string();
    for (auto& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".fxp" || ext == ".fxb") return PresetKind::Fxp;
    if (ext == ".vstpreset") return PresetKind::VstPreset;
    if (ext == ".odin") return PresetKind::JuceValueTree;
    if (ext == ".mlprog") return PresetKind::JuceXml;
    if (ext == ".clap-preset") return PresetKind::ClapState;
    return PresetKind::Other;
}

bool PresetToState(PresetKind kind, const std::vector<uint8_t>& file, std::vector<uint8_t>& state, std::string& error)
{
    switch (kind)
    {
    case PresetKind::Fxp:
    {
        FxpPreset fxp;
        if (!ParseFxp(file, fxp))
        {
            error = "not a valid .fxp / .fxb file";
            return false;
        }
        if (!fxp.isChunk)
        {
            error = "this preset is a VST2 parameter list, which only a VST2 build of the plugin can take";
            return false;
        }
        state = fxp.chunk;
        return true;
    }
    case PresetKind::JuceValueTree:
    {
        std::string xml;
        if (!ValueTreeBinaryToXml(file, xml, error)) return false;
        state = XmlToJuceStateBlock(xml);
        return true;
    }
    case PresetKind::JuceXml:
    {
        // the file is the XML itself; the state is that XML in copyXmlToBinary form
        size_t i = 0;
        if (file.size() >= 3 && file[0] == 0xEF && file[1] == 0xBB && file[2] == 0xBF) i = 3;
        while (i < file.size() && (file[i] == ' ' || file[i] == '\t' || file[i] == '\r' || file[i] == '\n')) ++i;
        if (i >= file.size() || file[i] != '<')
        {
            error = "not an XML preset";
            return false;
        }
        state = XmlToJuceStateBlock(std::string(file.begin() + std::ptrdiff_t(i), file.end()));
        return true;
    }
    case PresetKind::VstPreset: error = "a .vstpreset is for VST3 plugins"; return false;
    case PresetKind::ClapState:
    case PresetKind::Other: state = file; return true;
    }
    return false;
}

} // namespace scc::host
