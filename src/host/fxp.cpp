#include "fxp.h"

#include <cstring>
#include <filesystem>
#include <fstream>

namespace scc::host
{

namespace
{
uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]); }

bool Is(const uint8_t* p, const char* magic) { return std::memcmp(p, magic, 4) == 0; }
} // namespace

bool ParseFxp(const std::vector<uint8_t>& b, FxpPreset& out)
{
    out = {};
    // Common header: 'CcnK', byteSize, fxMagic, version, fxID, fxVersion, then per kind.
    if (b.size() < 28 || !Is(b.data(), "CcnK")) return false;
    const uint8_t* fxMagic = b.data() + 8;
    out.pluginId = Be32(b.data() + 16);
    out.pluginVersion = Be32(b.data() + 20);
    const uint32_t count = Be32(b.data() + 24); // numParams / numPrograms

    if (Is(fxMagic, "FxCk") || Is(fxMagic, "FPCh"))
    {
        if (b.size() < 56) return false;
        const char* name = reinterpret_cast<const char*>(b.data() + 28);
        out.name.assign(name, strnlen(name, 28));
        if (Is(fxMagic, "FPCh"))
        {
            if (b.size() < 60) return false;
            const uint32_t size = Be32(b.data() + 56);
            if (size > b.size() - 60) return false;
            out.isChunk = true;
            out.chunk.assign(b.begin() + 60, b.begin() + 60 + size);
            return true;
        }
        if (count > (b.size() - 56) / 4) return false;
        out.params.resize(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t u = Be32(b.data() + 56 + 4 * size_t(i));
            float f;
            std::memcpy(&f, &u, 4);
            out.params[i] = f;
        }
        return true;
    }
    if (Is(fxMagic, "FBCh"))
    {
        // bank chunk: 'CcnK' size 'FBCh' version fxID fxVersion numPrograms currentProgram(4) future(124) size chunk
        constexpr size_t kChunkSizeAt = 28 + 4 + 124;
        if (b.size() < kChunkSizeAt + 4) return false;
        const uint32_t size = Be32(b.data() + kChunkSizeAt);
        if (size > b.size() - kChunkSizeAt - 4) return false;
        out.isBank = true;
        out.isChunk = true;
        out.chunk.assign(b.begin() + kChunkSizeAt + 4, b.begin() + kChunkSizeAt + 4 + size);
        return true;
    }
    return false; // 'FxBk' banks of parameter lists are not supported
}

bool ReadFile(const std::string& utf8Path, std::vector<uint8_t>& out)
{
    std::ifstream f(std::filesystem::u8path(utf8Path), std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const auto size = f.tellg();
    if (size < 0) return false;
    f.seekg(0);
    out.resize(size_t(size));
    if (size > 0) f.read(reinterpret_cast<char*>(out.data()), size);
    return bool(f);
}

std::string FourCc(uint32_t id)
{
    std::string s;
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        const char c = char((id >> shift) & 0xFF);
        s += (c >= 32 && c < 127) ? c : '?';
    }
    return s;
}

} // namespace scc::host
