#include "state_layers.h"

#include <cstring>

namespace scc::host
{

namespace
{

constexpr char kJucePrivate[] = "JUCEPrivateData";
constexpr size_t kJucePrivateLen = sizeof(kJucePrivate) - 1;

uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]); }
void PutBe32(uint8_t* p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i));
}
uint64_t Le64(const uint8_t* p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
bool Is(const uint8_t* p, const char* magic) { return std::memcmp(p, magic, 4) == 0; }

/// Where the VST2 chunk of a "CcnK" block starts (its size is the 4 bytes before), or 0.
size_t CcnkChunkAt(const std::vector<uint8_t>& b, size_t at)
{
    if (b.size() < at + 28 || !Is(b.data() + at, "CcnK")) return 0;
    const uint8_t* magic = b.data() + at + 8;
    if (Is(magic, "FPCh")) return at + 60;   // program: name (28 bytes), chunk size
    if (Is(magic, "FBCh")) return at + 160;  // bank: current program, 124 reserved bytes, chunk size
    return 0;
}

/// JUCE's private data at the end of bytes[0, end): an int64 0, the data, its size (int64), the
/// marker. Its length, or 0 when it is not there.
size_t JucePrivateTail(const std::vector<uint8_t>& b, size_t end)
{
    if (end < 8 + 8 + kJucePrivateLen || std::memcmp(b.data() + end - kJucePrivateLen, kJucePrivate, kJucePrivateLen) != 0) return 0;
    const uint64_t n = Le64(b.data() + end - kJucePrivateLen - 8);
    if (n > end - (8 + 8 + kJucePrivateLen)) return 0;
    const size_t len = size_t(n) + 8 + 8 + kJucePrivateLen;
    for (size_t i = end - len; i < end - len + 8; ++i)
        if (b[i] != 0) return 0;
    return len;
}

} // namespace

StateLayers SplitState(const std::vector<uint8_t>& s)
{
    StateLayers out;
    size_t begin = 0, end = s.size();
    // "VstW", header size, version, bypass (big endian), then the VST2 program or bank
    if (s.size() >= 8 && Is(s.data(), "VstW"))
    {
        const size_t ccnk = 8 + size_t(Be32(s.data() + 4));
        const size_t chunkAt = CcnkChunkAt(s, ccnk);
        if (chunkAt && s.size() >= chunkAt)
        {
            const uint32_t chunkSize = Be32(s.data() + chunkAt - 4);
            if (chunkSize <= s.size() - chunkAt)
            {
                out.vst2Chunk = true;
                begin = chunkAt;
                end = chunkAt + chunkSize;
            }
        }
    }
    const size_t juce = JucePrivateTail(s, end);
    out.chunkTail = out.vst2Chunk ? juce : 0;
    if (!out.vst2Chunk && !juce)
    {
        out.core = s;
        return out;
    }
    out.head.assign(s.begin(), s.begin() + std::ptrdiff_t(begin));
    out.core.assign(s.begin() + std::ptrdiff_t(begin), s.begin() + std::ptrdiff_t(end - juce));
    out.tail.assign(s.begin() + std::ptrdiff_t(end - juce), s.end());
    return out;
}

std::vector<uint8_t> JoinState(const StateLayers& like, const std::vector<uint8_t>& core)
{
    std::vector<uint8_t> out = like.head;
    if (like.vst2Chunk && out.size() >= 4)
    {
        // the chunk size, and the "CcnK" block size: everything after its first 8 bytes
        const uint32_t chunk = uint32_t(core.size() + like.chunkTail);
        const int64_t grow = int64_t(core.size()) - int64_t(like.core.size());
        PutBe32(out.data() + out.size() - 4, chunk);
        const size_t ccnk = 8 + size_t(Be32(out.data() + 4));
        if (ccnk + 8 <= out.size()) PutBe32(out.data() + ccnk + 4, uint32_t(int64_t(Be32(out.data() + ccnk + 4)) + grow));
    }
    out.insert(out.end(), core.begin(), core.end());
    out.insert(out.end(), like.tail.begin(), like.tail.end());
    return out;
}

bool VstPresetComponentState(const std::vector<uint8_t>& f, std::vector<uint8_t>& comp)
{
    // 'VST3', version (int32), class id (32 ASCII characters), chunk list offset (int64), all little
    // endian; the list: 'List', count, then per chunk an id, offset (int64) and size (int64)
    if (f.size() < 48 || !Is(f.data(), "VST3")) return false;
    const uint64_t list = Le64(f.data() + 40);
    if (list > f.size() - 8 || !Is(f.data() + list, "List")) return false;
    const uint32_t count = uint32_t(f[list + 4]) | uint32_t(f[list + 5]) << 8 | uint32_t(f[list + 6]) << 16 | uint32_t(f[list + 7]) << 24;
    for (uint32_t i = 0; i < count; ++i)
    {
        const size_t e = size_t(list) + 8 + 20 * size_t(i);
        if (e + 20 > f.size()) return false;
        if (!Is(f.data() + e, "Comp")) continue;
        const uint64_t at = Le64(f.data() + e + 4), size = Le64(f.data() + e + 12);
        if (at > f.size() || size > f.size() - at) return false;
        comp.assign(f.begin() + std::ptrdiff_t(at), f.begin() + std::ptrdiff_t(at + size));
        return true;
    }
    return false;
}

} // namespace scc::host
