#include "patch_info.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace scc
{
namespace
{

constexpr size_t kMaxValue = 2000; ///< longer values are data, not names or comments

std::string Trim(std::string s)
{
    auto space = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && space(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t a = 0;
    while (a < s.size() && space(static_cast<unsigned char>(s[a]))) ++a;
    return s.substr(a);
}

std::string Lower(std::string s)
{
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void AppendUtf8(std::string& out, uint32_t cp)
{
    if (cp < 0x80)
        out += static_cast<char>(cp);
    else if (cp < 0x800)
    {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else
    {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

/// The JSON string that starts right after the opening quote at `at`; false when it does not end
/// within kMaxValue bytes or holds a control byte (then it is not text).
bool JsonString(std::string_view s, size_t at, std::string& out)
{
    out.clear();
    for (size_t i = at; i < s.size() && i - at <= kMaxValue; ++i)
    {
        const char c = s[i];
        if (c == '"') return true;
        if (static_cast<unsigned char>(c) < 0x20) return false;
        if (c != '\\')
        {
            out += c;
            continue;
        }
        if (++i >= s.size()) return false;
        switch (s[i])
        {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': break;
        case 'u':
            if (i + 4 < s.size())
            {
                const std::string hex(s.substr(i + 1, 4));
                char* end = nullptr;
                const unsigned long cp = std::strtoul(hex.c_str(), &end, 16);
                if (end == hex.c_str() + 4) AppendUtf8(out, static_cast<uint32_t>(cp));
                i += 4;
            }
            break;
        default: out += s[i]; break; // \" \\ \/
        }
    }
    return false;
}

/// The first `"key" : "value"` in the text.
bool FindJson(std::string_view s, const char* key, std::string& out)
{
    const std::string needle = std::string("\"") + key + "\"";
    for (size_t at = s.find(needle); at != std::string_view::npos; at = s.find(needle, at + 1))
    {
        size_t i = at + needle.size();
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
        if (i >= s.size() || s[i] != ':') continue;
        ++i;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
        if (i >= s.size() || s[i] != '"') continue;
        if (JsonString(s, i + 1, out)) return true;
    }
    return false;
}

std::string XmlUnescape(std::string_view v)
{
    std::string out;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (v[i] != '&')
        {
            out += v[i];
            continue;
        }
        const size_t semi = v.find(';', i);
        if (semi == std::string_view::npos || semi - i > 10)
        {
            out += v[i];
            continue;
        }
        const std::string_view e = v.substr(i + 1, semi - i - 1);
        if (e == "amp") out += '&';
        else if (e == "lt") out += '<';
        else if (e == "gt") out += '>';
        else if (e == "quot") out += '"';
        else if (e == "apos") out += '\'';
        else if (!e.empty() && e[0] == '#')
        {
            const std::string num(e.substr(1));
            const bool hex = !num.empty() && (num[0] == 'x' || num[0] == 'X');
            AppendUtf8(out, static_cast<uint32_t>(std::strtoul(num.c_str() + (hex ? 1 : 0), nullptr, hex ? 16 : 10)));
        }
        else
        {
            out += v.substr(i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

/// The value of attribute `name="..."` (or '...') in the text from `from` to `to`; the name must start
/// after a space so that "name" does not match "presetname".
bool FindXmlAttr(std::string_view s, const char* name, std::string& out, size_t from = 0, size_t to = std::string_view::npos)
{
    const std::string_view area = s.substr(from, to == std::string_view::npos ? std::string_view::npos : to - from);
    const std::string needle = std::string(name) + "=";
    for (size_t at = area.find(needle); at != std::string_view::npos; at = area.find(needle, at + 1))
    {
        if (at == 0 || !std::isspace(static_cast<unsigned char>(area[at - 1]))) continue;
        const size_t q = at + needle.size();
        if (q >= area.size() || (area[q] != '"' && area[q] != '\'')) continue;
        const size_t end = area.find(area[q], q + 1);
        if (end == std::string_view::npos || end - q > kMaxValue) continue;
        out = XmlUnescape(area.substr(q + 1, end - q - 1));
        return true;
    }
    return false;
}

/// Where the JSON string value of the first `"key" : "..."` is (after its opening quote, up to its
/// closing one); false when the text has none.
bool FindJsonValueSpan(std::string_view s, const char* key, size_t& begin, size_t& end)
{
    const std::string needle = std::string("\"") + key + "\"";
    for (size_t at = s.find(needle); at != std::string_view::npos; at = s.find(needle, at + 1))
    {
        size_t i = at + needle.size();
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
        if (i >= s.size() || s[i] != ':') continue;
        ++i;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
        if (i >= s.size() || s[i] != '"') continue;
        for (size_t j = i + 1; j < s.size() && j - i <= kMaxValue; ++j)
        {
            if (s[j] == '\\')
            {
                ++j;
                continue;
            }
            if (s[j] != '"') continue;
            begin = i + 1;
            end = j;
            return true;
        }
    }
    return false;
}

/// Where the value of attribute `name="..."` is, as FindXmlAttr finds it.
bool FindXmlAttrSpan(std::string_view s, const char* name, size_t& begin, size_t& end)
{
    const std::string needle = std::string(name) + "=";
    for (size_t at = s.find(needle); at != std::string_view::npos; at = s.find(needle, at + 1))
    {
        if (at == 0 || !std::isspace(static_cast<unsigned char>(s[at - 1]))) continue;
        const size_t q = at + needle.size();
        if (q >= s.size() || (s[q] != '"' && s[q] != '\'')) continue;
        const size_t close = s.find(s[q], q + 1);
        if (close == std::string_view::npos || close - q > kMaxValue) continue;
        begin = q + 1;
        end = close;
        return true;
    }
    return false;
}

std::string JsonEscape(const std::string& v)
{
    std::string out;
    for (const char c : v)
    {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) continue;
        out += c;
    }
    return out;
}

std::string XmlEscape(const std::string& v)
{
    std::string out;
    for (const char c : v)
    {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else if (c == '\'') out += "&apos;";
        else if (static_cast<unsigned char>(c) >= 0x20) out += c;
    }
    return out;
}

/// The name put into XML text at its first presetName-like attribute; false without one.
bool WriteXmlName(std::string& xml, const std::string& name)
{
    for (const char* attr : {"presetName", "patchName", "preset_name", "patch_name", "programName", "PresetName", "currentPresetName"})
    {
        size_t b = 0, e = 0;
        if (!FindXmlAttrSpan(xml, attr, b, e)) continue;
        xml.replace(b, e - b, XmlEscape(name));
        return true;
    }
    return false;
}

void Keep(std::string& field, std::string value)
{
    value = Trim(std::move(value));
    if (field.empty() && !value.empty()) field = std::move(value);
}

} // namespace

bool IsPlaceholderPatchName(const std::string& name)
{
    static const char* const kPlaceholders[] = {"init", "init patch", "init preset", "initial", "initialize", "default", "default patch",
                                                "default preset", "untitled", "new patch", "new preset", "basic", "program 1", "patch"};
    const std::string n = Lower(Trim(name));
    if (n.empty()) return true;
    return std::any_of(std::begin(kPlaceholders), std::end(kPlaceholders), [&](const char* p) { return n == p; });
}

std::string PatchNameFromValue(std::string value)
{
    value = Trim(std::move(value));
    const size_t slash = value.find_last_of("/\\");
    if (slash != std::string::npos)
    {
        value = value.substr(slash + 1);
        const size_t dot = value.rfind('.');
        if (dot != std::string::npos && dot > 0 && value.size() - dot <= 12) value.resize(dot);
    }
    return Trim(std::move(value));
}

PatchInfo ReadPatchInfo(const std::vector<uint8_t>& state)
{
    PatchInfo info;
    const std::string_view s(reinterpret_cast<const char*>(state.data()), state.size());
    std::string v;

    // Surge XT: <meta name="" category="" comment="" author="" ...>
    for (size_t at = s.find("<meta "); at != std::string_view::npos; at = s.find("<meta ", at + 1))
    {
        const size_t end = s.find('>', at);
        if (end == std::string_view::npos) break;
        if (FindXmlAttr(s, "name", v, at, end))
        {
            Keep(info.name, PatchNameFromValue(v));
            if (FindXmlAttr(s, "author", v, at, end)) Keep(info.author, v);
            if (FindXmlAttr(s, "category", v, at, end)) Keep(info.category, v);
            if (FindXmlAttr(s, "comment", v, at, end)) Keep(info.comment, v);
            break;
        }
    }

    // JSON (Vital and others). The top level of Vital's state comes first, before the wavetables
    // that carry "author" keys of their own, so the first match is the patch's.
    for (const char* key : {"preset_name", "presetName", "patch_name", "patchName", "program_name", "programName"})
        if (info.name.empty() && FindJson(s, key, v)) Keep(info.name, PatchNameFromValue(v));
    if (!info.name.empty() || FindJson(s, "preset_style", v))
    {
        if (FindJson(s, "author", v)) Keep(info.author, v);
        if (FindJson(s, "preset_style", v)) Keep(info.category, v);
        if (FindJson(s, "comments", v)) Keep(info.comment, v);
    }

    // XML attributes of JUCE ValueTree states and the like
    for (const char* attr : {"presetName", "patchName", "preset_name", "patch_name", "programName", "PresetName", "currentPresetName"})
        if (info.name.empty() && FindXmlAttr(s, attr, v)) Keep(info.name, PatchNameFromValue(v));

    if (IsPlaceholderPatchName(info.name)) info.name.clear();
    return info;
}

bool WritePatchName(std::vector<uint8_t>& state, const std::string& name)
{
    std::string s(state.begin(), state.end());
    size_t lead = 0;
    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF) lead = 3;
    while (lead < s.size() && std::isspace(static_cast<unsigned char>(s[lead]))) ++lead;

    // a state that is JSON and nothing else (Vital): its first name key, as ReadPatchInfo reads it
    if (lead < s.size() && s[lead] == '{')
    {
        for (const char* key : {"preset_name", "presetName", "patch_name", "patchName", "program_name", "programName"})
        {
            size_t b = 0, e = 0;
            if (!FindJsonValueSpan(s, key, b, e)) continue;
            s.replace(b, e - b, JsonEscape(name));
            state.assign(s.begin(), s.end());
            return true;
        }
        return false;
    }
    // XML text, or a JUCE state block: "VC2!", the text's length with its NUL (32-bit, little endian),
    // the text, a NUL; whatever follows the block stays
    if (lead < s.size() && s[lead] == '<') return WriteXmlName(s, name) && (state.assign(s.begin(), s.end()), true);
    if (s.size() >= 9 && s.compare(0, 4, "VC2!") == 0)
    {
        const uint32_t n = uint32_t(state[4]) | uint32_t(state[5]) << 8 | uint32_t(state[6]) << 16 | uint32_t(state[7]) << 24;
        if (n == 0 || 8 + size_t(n) > s.size()) return false;
        std::string xml = s.substr(8, n);
        xml.resize(std::strlen(xml.c_str()));
        if (!WriteXmlName(xml, name)) return false;
        const uint32_t len = uint32_t(xml.size() + 1);
        std::string out = "VC2!";
        for (int i = 0; i < 4; ++i) out += static_cast<char>(len >> (8 * i));
        out += xml;
        out += '\0';
        out += s.substr(8 + n);
        state.assign(out.begin(), out.end());
        return true;
    }
    return false;
}

} // namespace scc
