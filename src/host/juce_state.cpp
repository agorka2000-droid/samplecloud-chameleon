#include "juce_state.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace scc::host
{

namespace
{

class Reader
{
public:
    explicit Reader(const std::vector<uint8_t>& b) : m_b(b) {}

    bool String(std::string& out)
    {
        const size_t start = m_pos;
        while (m_pos < m_b.size() && m_b[m_pos] != 0) ++m_pos;
        if (m_pos >= m_b.size()) return false;
        out.assign(reinterpret_cast<const char*>(m_b.data() + start), m_pos - start);
        ++m_pos; // the NUL
        return true;
    }

    /// juce::OutputStream::writeCompressedInt: a byte with the count (bit 7: negative), then that
    /// many little-endian bytes.
    bool CompressedInt(int64_t& out)
    {
        if (m_pos >= m_b.size()) return false;
        const uint8_t head = m_b[m_pos++];
        const int n = head & 0x7F;
        if (n > 4 || m_pos + size_t(n) > m_b.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) v |= uint32_t(m_b[m_pos++]) << (8 * i);
        out = (head & 0x80) ? -int64_t(v) : int64_t(v);
        return true;
    }

    bool Bytes(size_t n, const uint8_t*& p)
    {
        if (m_pos + n > m_b.size()) return false;
        p = m_b.data() + m_pos;
        m_pos += n;
        return true;
    }

private:
    const std::vector<uint8_t>& m_b;
    size_t m_pos = 0;
};

void AppendEscaped(std::string& out, const std::string& s)
{
    // as juce::XmlElement writes attribute values
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        default:
            if (c < 32)
            {
                out += "&#";
                out += std::to_string(int(c));
                out += ';';
            }
            else
                out += char(c);
        }
    }
}

std::string DoubleText(double d)
{
    // the shortest text that reads back as the same double, like juce's serialiseDouble
    if (std::isfinite(d) && d == std::floor(d) && std::fabs(d) < 1e15)
    {
        char buf[32];
        auto r = std::to_chars(buf, buf + sizeof(buf), int64_t(d));
        return std::string(buf, r.ptr) + ".0";
    }
    char buf[64];
#if defined(__APPLE__)
    // to_chars for doubles needs macOS 13.3: the fewest digits that read back as the same value
    for (int digits = 1; digits <= 17; ++digits)
    {
        std::snprintf(buf, sizeof(buf), "%.*g", digits, d);
        if (std::strtod(buf, nullptr) == d) break;
    }
    return buf;
#else
    auto r = std::to_chars(buf, buf + sizeof(buf), d);
    return std::string(buf, r.ptr);
#endif
}

/// juce::MemoryBlock::toBase64Encoding (its own format: "<size>." and 6-bit groups, LSB first).
std::string JuceBase64(const uint8_t* p, size_t size)
{
    static const char table[] = ".ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+";
    std::string out = std::to_string(size) + ".";
    const size_t numChars = ((size << 3) + 5) / 6;
    for (size_t i = 0; i < numChars; ++i)
    {
        const size_t bitStart = i * 6;
        int value = 0;
        for (int bit = 0; bit < 6; ++bit)
        {
            const size_t b = bitStart + size_t(bit);
            if (b / 8 < size && (p[b / 8] >> (b % 8)) & 1) value |= 1 << bit;
        }
        out += table[value];
    }
    return out;
}

/// A juce::var as ValueTree::createXml writes it (var::toString).
bool VarText(Reader& r, std::string& out, std::string& error)
{
    int64_t size = 0;
    if (!r.CompressedInt(size) || size < 0)
    {
        error = "bad property size";
        return false;
    }
    if (size == 0)
    {
        out.clear();
        return true;
    }
    const uint8_t* p = nullptr;
    if (!r.Bytes(size_t(size), p)) return false;
    const uint8_t type = p[0];
    const uint8_t* data = p + 1;
    const size_t n = size_t(size) - 1;
    switch (type)
    {
    case 1: // int
    {
        int32_t v = 0;
        if (n < 4) return false;
        std::memcpy(&v, data, 4);
        out = std::to_string(v);
        return true;
    }
    case 2: out = "1"; return true; // true
    case 3: out = "0"; return true; // false
    case 4: // double
    {
        double v = 0;
        if (n < 8) return false;
        std::memcpy(&v, data, 8);
        out = DoubleText(v);
        return true;
    }
    case 5: // string, NUL-terminated
        out.assign(reinterpret_cast<const char*>(data), strnlen(reinterpret_cast<const char*>(data), n));
        return true;
    case 6: // int64
    {
        int64_t v = 0;
        if (n < 8) return false;
        std::memcpy(&v, data, 8);
        out = std::to_string(v);
        return true;
    }
    case 8: out = JuceBase64(data, n); return true; // binary
    case 7:                                         // array: var::toString gives nothing
    case 9:                                         // undefined / void
        out.clear();
        return true;
    default: error = "unknown property type " + std::to_string(int(type)); return false;
    }
}

bool TreeToXml(Reader& r, std::string& xml, int depth, std::string& error)
{
    if (depth > 64)
    {
        error = "tree too deep";
        return false;
    }
    std::string type;
    if (!r.String(type) || type.empty())
    {
        error = "bad tree type";
        return false;
    }
    xml += '<';
    xml += type;
    int64_t numProps = 0;
    if (!r.CompressedInt(numProps) || numProps < 0) return false;
    for (int64_t i = 0; i < numProps; ++i)
    {
        std::string name, value;
        if (!r.String(name) || !VarText(r, value, error)) return false;
        xml += ' ';
        xml += name;
        xml += "=\"";
        AppendEscaped(xml, value);
        xml += '"';
    }
    int64_t numChildren = 0;
    if (!r.CompressedInt(numChildren) || numChildren < 0) return false;
    if (numChildren == 0)
    {
        xml += "/>";
        return true;
    }
    xml += '>';
    for (int64_t i = 0; i < numChildren; ++i)
        if (!TreeToXml(r, xml, depth + 1, error)) return false;
    xml += "</";
    xml += type;
    xml += '>';
    return true;
}

} // namespace

bool ValueTreeBinaryToXml(const std::vector<uint8_t>& in, std::string& xml, std::string& error)
{
    Reader r(in);
    xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
    if (TreeToXml(r, xml, 0, error)) return true;
    if (error.empty()) error = "not a JUCE ValueTree";
    return false;
}

std::vector<uint8_t> XmlToJuceStateBlock(const std::string& xml)
{
    std::vector<uint8_t> out;
    auto put32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i)));
    };
    put32(0x21324356); // "VC2!"
    put32(uint32_t(xml.size())); // the text without its NUL, as copyXmlToBinary writes it
    out.insert(out.end(), xml.begin(), xml.end());
    out.push_back(0);
    return out;
}

namespace
{
/// A packed DX7 voice (128 bytes in a cartridge) as Dexed keeps its current program: the 155
/// parameters of a single-voice dump, then 6 bytes Dexed leaves at 0.
std::vector<uint8_t> UnpackDx7Voice(const uint8_t* p)
{
    std::vector<uint8_t> out(161, 0);
    for (int op = 0; op < 6; ++op)
    {
        const uint8_t* b = p + op * 17;
        uint8_t* o = out.data() + op * 21;
        for (int i = 0; i < 11; ++i) o[i] = b[i]; // EG rates and levels, break point, depths
        o[11] = b[11] & 3;                        // left curve
        o[12] = (b[11] >> 2) & 3;                 // right curve
        o[13] = b[12] & 7;                        // rate scaling
        o[20] = (b[12] >> 3) & 15;                // detune
        o[14] = b[13] & 3;                        // amp mod sensitivity
        o[15] = (b[13] >> 2) & 7;                 // key velocity sensitivity
        o[16] = b[14];                            // output level
        o[17] = b[15] & 1;                        // oscillator mode
        o[18] = (b[15] >> 1) & 31;                // coarse
        o[19] = b[16];                            // fine
    }
    const uint8_t* g = p + 102;
    for (int i = 0; i < 8; ++i) out[126 + i] = g[i]; // pitch EG
    out[134] = g[8] & 31;                            // algorithm
    out[135] = g[9] & 7;                             // feedback
    out[136] = (g[9] >> 3) & 1;                      // oscillator key sync
    for (int i = 0; i < 4; ++i) out[137 + i] = g[10 + i]; // LFO speed, delay, pitch and amp depth
    out[141] = g[14] & 1;                            // LFO key sync
    out[142] = (g[14] >> 1) & 7;                     // LFO wave
    out[143] = (g[14] >> 4) & 7;                     // pitch mod sensitivity
    out[144] = g[15];                                // transpose
    for (int i = 0; i < 10; ++i) out[145 + i] = g[16 + i]; // name
    return out;
}
} // namespace

bool Dx7CartridgeToDexedState(const std::vector<uint8_t>& syx, std::vector<uint8_t>& state, std::string& error)
{
    // F0 43 0n 09 20 00, 4096 bytes of voices, checksum, F7
    if (syx.size() != 4104 || syx[0] != 0xF0 || syx[1] != 0x43 || syx[3] != 0x09 || syx[4] != 0x20 || syx[5] != 0x00 || syx[4103] != 0xF7)
    {
        error = "not a 32-voice DX7 cartridge";
        return false;
    }
    // slot 1 also as the current program: Dexed plays that, not the cartridge's slot
    const std::vector<uint8_t> voice = UnpackDx7Voice(syx.data() + 6);
    // the attributes as a new Dexed saves them: one it lacks reads as 0 (gain 0 is silence)
    state = XmlToJuceStateBlock("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                "<dexedState cutoff=\"1.0\" reso=\"0.0\" gain=\"1.0\" currentProgram=\"0\" engineType=\"1\" masterTune=\"0\" "
                                "opSwitch=\"111111\" transpose12AsScale=\"1\" mpeEnabled=\"0\" mpePitchBendRange=\"24\" monoMode=\"0\" "
                                "portamento=\"0\" glissando=\"0\" wheelMod=\"0 0 0 0\" footMod=\"0 0 0 0\" breathMod=\"0 0 0 0\" "
                                "aftertouchMod=\"0 0 0 0\"><dexedBlob base64:sysex=\"" +
                                JuceBase64(syx.data(), syx.size()) + "\" base64:program=\"" + JuceBase64(voice.data(), voice.size()) +
                                "\"/><midiCC/></dexedState>\n");
    return true;
}

} // namespace scc::host
