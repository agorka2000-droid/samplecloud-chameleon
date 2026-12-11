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

} // namespace scc
