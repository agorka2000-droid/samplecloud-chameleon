#include "preset_files.h"

#include "fxp.h"
#include "juce_state.h"
#include "state_layers.h"

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <cstring>
#include <filesystem>

namespace scc::host
{

namespace
{

/// The XML of a JUCE state block (copyXmlToBinary): "VC2!", a 32-bit length, the text, a NUL.
bool JuceStateBlockXml(const std::vector<uint8_t>& block, std::string& xml)
{
    if (block.size() < 9 || std::memcmp(block.data(), "VC2!", 4) != 0) return false;
    const uint32_t n = uint32_t(block[4]) | uint32_t(block[5]) << 8 | uint32_t(block[6]) << 16 | uint32_t(block[7]) << 24;
    if (n == 0 || 8 + size_t(n) > block.size()) return false;
    xml.assign(reinterpret_cast<const char*>(block.data()) + 8, n);
    xml.resize(std::strlen(xml.c_str()));
    return true;
}

/// OB-Xf's .fxp holds one program: <OB-Xf ob-xf_version=".." programName=".." (parameters) />.
/// Its plugin state has the program as a child: <OB-Xf ob-xf_version=".."><program .. /></OB-Xf>,
/// and it ignores a state without one. Returns false when the chunk is not such a program.
bool ObxfProgramToState(const std::vector<uint8_t>& chunk, std::vector<uint8_t>& state)
{
    std::string xml;
    if (!JuceStateBlockXml(chunk, xml)) return false;
    const size_t root = xml.find("<OB-Xf");
    if (root == std::string::npos || xml.find("<program", root) != std::string::npos) return false;
    // the end of the root's start tag: the first '>' outside an attribute value
    size_t end = root;
    char quote = 0;
    for (; end < xml.size(); ++end)
    {
        const char c = xml[end];
        if (quote)
        {
            if (c == quote) quote = 0;
        }
        else if (c == '"' || c == '\'')
            quote = c;
        else if (c == '>')
            break;
    }
    if (end >= xml.size()) return false;
    std::string attrs = xml.substr(root + 6, end - root - 6);
    while (!attrs.empty() && (attrs.back() == '/' || attrs.back() == ' ')) attrs.pop_back();
    std::string version;
    const size_t v = attrs.find("ob-xf_version=\"");
    if (v != std::string::npos)
    {
        const size_t q = attrs.find('"', v + 15);
        if (q != std::string::npos) version = attrs.substr(v + 15, q - v - 15);
    }
    state = XmlToJuceStateBlock("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<OB-Xf ob-xf_version=\"" + version +
                                "\" single-program-format=\"1\"><program" + attrs + "/></OB-Xf>");
    return true;
}

/// Firefly Synth 2 keeps its patches and its state in one container: a magic GUID, a 32-bit format
/// version and zlib-compressed JSON. A patch leaves out the theme, the instance name and the GUI
/// parameters, and the plugin's state loader (CLAP and VST3) refuses JSON without them; given
/// defaults for those, a patch loads as state.
bool Firefly2PatchToState(const std::vector<uint8_t>& file, std::vector<uint8_t>& state, std::string& error)
{
    static const char kMagic[] = "{84A1EBED-4BE5-47F2-8E53-13B965628974}";
    const size_t head = sizeof(kMagic) - 1 + 4;
    if (file.size() <= head || std::memcmp(file.data(), kMagic, sizeof(kMagic) - 1) != 0)
    {
        error = "not a Firefly Synth 2 preset";
        return false;
    }
    size_t textLen = 0;
    void* text = tinfl_decompress_mem_to_heap(file.data() + head, file.size() - head, &textLen, TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (!text)
    {
        error = "the Firefly Synth 2 preset is damaged";
        return false;
    }
    std::string s(static_cast<const char*>(text), textLen);
    mz_free(text);
    s.resize(std::strlen(s.c_str())); // JUCE writes a NUL after the text
    nlohmann::json j = nlohmann::json::parse(s, nullptr, false);
    if (!j.is_object() || !j.contains("audioParams"))
    {
        error = "the Firefly Synth 2 preset holds no patch";
        return false;
    }
    if (!j.contains("themeName")) j["themeName"] = "";
    if (!j.contains("instanceName")) j["instanceName"] = "";
    if (!j.contains("guiParams")) j["guiParams"] = nlohmann::json::array();
    std::string out = j.dump();
    out.push_back('\0');
    mz_ulong packedLen = mz_compressBound(mz_ulong(out.size()));
    std::vector<uint8_t> packed(packedLen);
    if (mz_compress2(packed.data(), &packedLen, reinterpret_cast<const unsigned char*>(out.data()), mz_ulong(out.size()), MZ_BEST_SPEED) != MZ_OK)
    {
        error = "cannot pack the Firefly Synth 2 state";
        return false;
    }
    state.assign(file.begin(), file.begin() + std::ptrdiff_t(head));
    state.insert(state.end(), packed.begin(), packed.begin() + std::ptrdiff_t(packedLen));
    return true;
}

} // namespace

PresetKind PresetKindOf(const std::string& utf8Path)
{
    std::string ext = std::filesystem::u8path(utf8Path).extension().u8string();
    for (auto& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".fxp" || ext == ".fxb") return PresetKind::Fxp;
    if (ext == ".vstpreset") return PresetKind::VstPreset;
    if (ext == ".odin") return PresetKind::JuceValueTree;
    if (ext == ".mlprog" || ext == ".xml") return PresetKind::JuceXml;
    if (ext == ".clap-preset") return PresetKind::ClapState;
    if (ext == ".ff2preset") return PresetKind::Firefly2;
    if (ext == ".syx") return PresetKind::Dx7Cartridge;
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
        if (fxp.isBank || FourCc(fxp.pluginId) != "OBXf" || !ObxfProgramToState(fxp.chunk, state)) state = fxp.chunk;
        return true;
    }
    case PresetKind::Firefly2: return Firefly2PatchToState(file, state, error);
    case PresetKind::Dx7Cartridge: return Dx7CartridgeToDexedState(file, state, error);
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
    case PresetKind::VstPreset:
    {
        // a VST3 build's component state; without the layers that build puts around it, the
        // synth's own state is what its CLAP build saves too (JUCE synths)
        std::vector<uint8_t> comp;
        if (!VstPresetComponentState(file, comp) || comp.empty())
        {
            error = "the .vstpreset holds no plugin state";
            return false;
        }
        state = SplitState(comp).core;
        return true;
    }
    case PresetKind::ClapState:
    case PresetKind::Other: state = file; return true;
    }
    return false;
}

} // namespace scc::host
