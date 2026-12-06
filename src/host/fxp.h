#pragma once
// VST2 preset files (.fxp program, .fxb bank), the format most synth presets in the catalog use.

#include <cstdint>
#include <string>
#include <vector>

namespace scc::host
{

struct FxpPreset
{
    bool isChunk = false;          ///< 'FPCh' / 'FBCh': opaque plugin data in chunk
    bool isBank = false;           ///< .fxb
    uint32_t pluginId = 0;         ///< the VST2 unique id ('fxID')
    uint32_t pluginVersion = 0;
    std::string name;              ///< program name (programs only)
    std::vector<uint8_t> chunk;    ///< isChunk
    std::vector<float> params;     ///< !isChunk, programs only: 0..1 per parameter
};

/// Parses an .fxp / .fxb file's bytes. False if they are not one.
bool ParseFxp(const std::vector<uint8_t>& bytes, FxpPreset& out);

bool ReadFile(const std::string& utf8Path, std::vector<uint8_t>& out);
/// "four" -> 'four' as the VST2 ids are written.
std::string FourCc(uint32_t id);

} // namespace scc::host
