#include "synth_profile.h"

#include "embedded_files.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace scc
{

using nlohmann::json;
using ojson = nlohmann::ordered_json;

namespace
{

/// j[key] without a copy; an empty object when it is not there
const json& Child(const json& j, const char* key)
{
    static const json kEmpty = json::object();
    return j.is_object() && j.contains(key) ? j[key] : kEmpty;
}

std::string Lower(std::string s)
{
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string Cut(std::string s, size_t maxChars)
{
    if (s.size() > maxChars)
    {
        s.resize(maxChars);
        s += "\n... (cut at " + std::to_string(maxChars) + " characters)";
    }
    return s;
}

/// {i} -> index, {n} -> index + 1
std::string Expand(std::string path, int index)
{
    for (const auto& [key, value] : {std::pair<const char*, int>{"{i}", index}, {"{n}", index + 1}})
        for (size_t at = path.find(key); at != std::string::npos; at = path.find(key, at))
            path.replace(at, 3, std::to_string(value));
    return path;
}

// ------------------------------------------------------------------------------------- JSON state

class JsonDoc final : public PatchDoc
{
public:
    JsonDoc(ojson root, std::string trail) : m_root(std::move(root)), m_trail(std::move(trail)) { m_container = "json"; }

    bool Get(const std::string& path, json& out) const override
    {
        const ojson* v = Find(path);
        if (!v) return false;
        out = json::parse(v->dump());
        return true;
    }

    bool Set(const std::string& path, const json& value) override
    {
        ojson* v = const_cast<ojson*>(Find(path));
        if (!v) return false;
        *v = ojson::parse(value.dump());
        return true;
    }

    std::vector<uint8_t> Encode() const override
    {
        const std::string s = m_root.dump(-1, ' ', false, ojson::error_handler_t::replace) + m_trail;
        return std::vector<uint8_t>(s.begin(), s.end());
    }

    std::string Dump(const std::string& path, size_t maxChars, size_t maxString) const override
    {
        const ojson* v = Find(path);
        if (!v) return "(nothing at " + path + ")";
        if (maxString == 0) return Cut(v->dump(1, ' ', false, ojson::error_handler_t::replace), maxChars);
        return Cut(Shorten(*v, maxString).dump(1, ' ', false, ojson::error_handler_t::replace), maxChars);
    }

    static ojson Shorten(const ojson& v, size_t maxString)
    {
        if (v.is_string())
        {
            const std::string& s = v.get_ref<const std::string&>();
            if (s.size() <= maxString) return v;
            return "<" + std::to_string(s.size()) + " characters: " + s.substr(0, 24) + "...>";
        }
        if (v.is_array())
        {
            ojson out = ojson::array();
            for (const auto& x : v) out.push_back(Shorten(x, maxString));
            return out;
        }
        if (v.is_object())
        {
            ojson out = ojson::object();
            for (auto it = v.begin(); it != v.end(); ++it) out[it.key()] = Shorten(it.value(), maxString);
            return out;
        }
        return v;
    }

    std::vector<std::string> NumericKeys(const std::string& path) const override
    {
        std::vector<std::string> out;
        const ojson* v = Find(path);
        if (!v || !v->is_object()) return out;
        for (auto it = v->begin(); it != v->end(); ++it)
            if (it.value().is_number()) out.push_back(it.key());
        std::sort(out.begin(), out.end());
        return out;
    }

private:
    const ojson* Find(const std::string& path) const
    {
        if (path.empty() || path == "/") return &m_root;
        try
        {
            const ojson::json_pointer p(path);
            return m_root.contains(p) ? &m_root.at(p) : nullptr;
        }
        catch (const std::exception&)
        {
            return nullptr;
        }
    }

    ojson m_root;
    std::string m_trail; ///< what followed the JSON text (Vital: a NUL)
};

// --------------------------------------------------------------------------------- JUCE XML state

std::string XmlUnescape(const std::string& v)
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
        if (semi == std::string::npos || semi - i > 10)
        {
            out += v[i];
            continue;
        }
        const std::string e = v.substr(i + 1, semi - i - 1);
        if (e == "amp") out += '&';
        else if (e == "lt") out += '<';
        else if (e == "gt") out += '>';
        else if (e == "quot") out += '"';
        else if (e == "apos") out += '\'';
        else if (!e.empty() && e[0] == '#')
        {
            const bool hex = e.size() > 1 && (e[1] == 'x' || e[1] == 'X');
            const unsigned long cp = std::strtoul(e.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10);
            if (cp < 0x80) out += static_cast<char>(cp);
            else if (cp < 0x800)
            {
                out += static_cast<char>(0xC0 | (cp >> 6));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
            else
            {
                out += static_cast<char>(0xE0 | ((cp >> 12) & 0x0F));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
        }
        else
            out += v.substr(i, semi - i + 1);
        i = semi;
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
        else if (static_cast<unsigned char>(c) >= 0x20) out += c;
    }
    return out;
}

/// An attribute value as JSON: a number when all of it reads as one.
json AttrValue(const std::string& raw)
{
    const std::string v = XmlUnescape(raw);
    if (!v.empty())
    {
        char* end = nullptr;
        const double d = std::strtod(v.c_str(), &end);
        if (end == v.c_str() + v.size() && std::isfinite(d))
        {
            if (d == std::floor(d) && std::fabs(d) < 1e15 && v.find_first_of(".eE") == std::string::npos) return json(static_cast<long long>(d));
            return json(d);
        }
    }
    return json(v);
}

std::string AttrText(const json& value)
{
    char buf[64];
    if (value.is_number_integer()) return std::to_string(value.get<long long>());
    if (value.is_number())
    {
        const double d = value.get<double>();
        if (d == std::floor(d) && std::fabs(d) < 1e15) std::snprintf(buf, sizeof buf, "%.1f", d);
        else std::snprintf(buf, sizeof buf, "%.9g", d);
        return buf;
    }
    if (value.is_boolean()) return value.get<bool>() ? "1" : "0";
    if (value.is_string()) return XmlEscape(value.get<std::string>());
    return XmlEscape(value.dump());
}

class XmlDoc final : public PatchDoc
{
public:
    XmlDoc(std::string xml, bool block, std::string trail) : m_xml(std::move(xml)), m_block(block), m_trail(std::move(trail)) { m_container = "juce-xml"; }

    bool Get(const std::string& path, json& out) const override
    {
        size_t b = 0, e = 0;
        if (!Locate(path, b, e)) return false;
        out = AttrValue(m_xml.substr(b, e - b));
        return true;
    }

    bool Set(const std::string& path, const json& value) override
    {
        size_t b = 0, e = 0;
        if (!Locate(path, b, e)) return false;
        m_xml.replace(b, e - b, AttrText(value));
        return true;
    }

    std::vector<uint8_t> Encode() const override
    {
        std::string out;
        if (m_block)
        {
            const uint32_t len = uint32_t(m_xml.size() + 1);
            out = "VC2!";
            for (int i = 0; i < 4; ++i) out += static_cast<char>(len >> (8 * i));
            out += m_xml;
            out += '\0';
        }
        else
            out = m_xml;
        out += m_trail;
        return std::vector<uint8_t>(out.begin(), out.end());
    }

    std::string Dump(const std::string& path, size_t maxChars, size_t) const override
    {
        if (path.empty() || path == "/") return Cut(m_xml, maxChars);
        size_t tagBegin = 0, tagEnd = 0;
        if (!Element(path.substr(0, path.find('@')), tagBegin, tagEnd)) return "(no element " + path + ")";
        return Cut(m_xml.substr(tagBegin, tagEnd - tagBegin + 1), maxChars);
    }

    std::vector<std::string> NumericKeys(const std::string&) const override { return {}; }

private:
    /// The start tag of the first element `tag` or `tag[key=value]`: [begin, end] with end at its '>'.
    bool Element(const std::string& selector, size_t& begin, size_t& end) const
    {
        std::string tag = selector, key, want;
        const size_t br = selector.find('[');
        if (br != std::string::npos)
        {
            tag = selector.substr(0, br);
            const size_t eq = selector.find('=', br), close = selector.find(']', br);
            if (eq == std::string::npos || close == std::string::npos || eq > close) return false;
            key = selector.substr(br + 1, eq - br - 1);
            want = selector.substr(eq + 1, close - eq - 1);
        }
        if (tag.empty()) return false;
        const std::string open = "<" + tag;
        for (size_t at = m_xml.find(open); at != std::string::npos; at = m_xml.find(open, at + 1))
        {
            const size_t after = at + open.size();
            if (after >= m_xml.size() || !(std::isspace(static_cast<unsigned char>(m_xml[after])) || m_xml[after] == '/' || m_xml[after] == '>')) continue;
            // the end of the start tag: the first '>' outside an attribute value
            size_t e = after;
            char quote = 0;
            for (; e < m_xml.size(); ++e)
            {
                const char c = m_xml[e];
                if (quote)
                {
                    if (c == quote) quote = 0;
                }
                else if (c == '"' || c == '\'')
                    quote = c;
                else if (c == '>')
                    break;
            }
            if (e >= m_xml.size()) return false;
            if (!key.empty())
            {
                size_t vb = 0, ve = 0;
                if (!Attr(at, e, key, vb, ve) || XmlUnescape(m_xml.substr(vb, ve - vb)) != want) continue;
            }
            begin = at;
            end = e;
            return true;
        }
        return false;
    }

    /// The value of attribute name inside [tagBegin, tagEnd).
    bool Attr(size_t tagBegin, size_t tagEnd, const std::string& name, size_t& b, size_t& e) const
    {
        const std::string needle = name + "=";
        for (size_t at = m_xml.find(needle, tagBegin); at != std::string::npos && at < tagEnd; at = m_xml.find(needle, at + 1))
        {
            if (!std::isspace(static_cast<unsigned char>(m_xml[at - 1]))) continue;
            const size_t q = at + needle.size();
            if (q >= tagEnd || (m_xml[q] != '"' && m_xml[q] != '\'')) continue;
            const size_t close = m_xml.find(m_xml[q], q + 1);
            if (close == std::string::npos || close > tagEnd) return false;
            b = q + 1;
            e = close;
            return true;
        }
        return false;
    }

    bool Locate(const std::string& path, size_t& b, size_t& e) const
    {
        const size_t at = path.find('@');
        if (at == std::string::npos) return false;
        size_t tb = 0, te = 0;
        return Element(path.substr(0, at), tb, te) && Attr(tb, te, path.substr(at + 1), b, e);
    }

    std::string m_xml;
    bool m_block;        ///< a JUCE state block ("VC2!", length, text, NUL), not bare text
    std::string m_trail; ///< bytes after the block
};

std::unique_ptr<PatchDoc> DecodeJson(const std::vector<uint8_t>& state, std::string& error)
{
    std::string text(state.begin(), state.end());
    std::string trail;
    while (!text.empty() && (text.back() == '\0' || std::isspace(static_cast<unsigned char>(text.back()))))
    {
        trail.insert(trail.begin(), text.back());
        text.pop_back();
    }
    size_t lead = 0;
    while (lead < text.size() && std::isspace(static_cast<unsigned char>(text[lead]))) ++lead;
    if (lead >= text.size() || text[lead] != '{')
    {
        error = "the state is not JSON";
        return nullptr;
    }
    ojson root = ojson::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object())
    {
        error = "the state does not parse as JSON";
        return nullptr;
    }
    return std::make_unique<JsonDoc>(std::move(root), std::move(trail));
}

std::unique_ptr<PatchDoc> DecodeJuceXml(const std::vector<uint8_t>& state, std::string& error)
{
    const std::string s(state.begin(), state.end());
    if (s.size() >= 9 && s.compare(0, 4, "VC2!") == 0)
    {
        const uint32_t n = uint32_t(state[4]) | uint32_t(state[5]) << 8 | uint32_t(state[6]) << 16 | uint32_t(state[7]) << 24;
        if (n == 0 || 8 + size_t(n) > s.size())
        {
            error = "the JUCE state block is damaged";
            return nullptr;
        }
        std::string xml = s.substr(8, n);
        xml.resize(std::strlen(xml.c_str()));
        return std::make_unique<XmlDoc>(std::move(xml), true, s.substr(8 + n));
    }
    size_t lead = 0;
    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB) lead = 3;
    while (lead < s.size() && std::isspace(static_cast<unsigned char>(s[lead]))) ++lead;
    if (lead < s.size() && s[lead] == '<') return std::make_unique<XmlDoc>(s, false, std::string());
    error = "the state is neither a JUCE state block nor XML";
    return nullptr;
}

// ------------------------------------------------------------------------------------ vocabularies

/// A field's allowed values: raw value -> the name shown, in order.
struct Vocabulary
{
    std::vector<std::pair<json, std::string>> entries;
    bool any = false; ///< no vocabulary: any value
};

Vocabulary VocabularyOf(const SynthProfile& p, const PatchDoc& doc, const json& field)
{
    Vocabulary v;
    if (!field.contains("values"))
    {
        v.any = true;
        return v;
    }
    const json& values = field["values"];
    json spec = values;
    if (values.is_string())
    {
        const auto& vocs = Child(p.j, "vocabularies");
        spec = vocs.contains(values.get<std::string>()) ? vocs[values.get<std::string>()] : json::object();
    }
    if (spec.is_array())
        for (const auto& x : spec) v.entries.emplace_back(x, x.is_string() ? x.get<std::string>() : x.dump());
    else if (spec.is_object())
    {
        if (spec.contains("values"))
            for (const auto& x : spec["values"]) v.entries.emplace_back(x, x.is_string() ? x.get<std::string>() : x.dump());
        if (spec.contains("map"))
            for (auto it = spec["map"].begin(); it != spec["map"].end(); ++it)
            {
                char* end = nullptr;
                const long long code = std::strtoll(it.key().c_str(), &end, 10);
                v.entries.emplace_back(*end == 0 ? json(code) : json(it.key()), it.value().get<std::string>());
            }
        if (spec.contains("keys_of"))
        {
            for (const auto& x : spec.value("extra", json::array())) v.entries.emplace_back(x, x.get<std::string>());
            for (const auto& k : doc.NumericKeys(spec["keys_of"].get<std::string>())) v.entries.emplace_back(json(k), k);
        }
    }
    return v;
}

bool SameValue(const json& a, const json& b)
{
    if (a.is_number() && b.is_number()) return std::fabs(a.get<double>() - b.get<double>()) < 1e-4;
    // a code written as text ("300") is the same as the number
    if (a.is_number() && b.is_string())
    {
        const json v = AttrValue(b.get<std::string>());
        return v.is_number() && std::fabs(a.get<double>() - v.get<double>()) < 1e-4;
    }
    if (a.is_string() && b.is_number()) return SameValue(b, a);
    return a == b;
}

json Display(const Vocabulary& v, const json& raw)
{
    if (v.any) return raw;
    for (const auto& [value, name] : v.entries)
        if (SameValue(value, raw)) return value.is_string() || name != value.dump() ? json(name) : raw; // a plain number list shows numbers
    return raw.is_string() ? raw : json("code " + raw.dump());
}

/// The raw value for what an assistant wrote: a vocabulary name (any case) or a raw value.
bool ToRaw(const Vocabulary& v, const json& field, const json& given, json& raw, std::string& error)
{
    if (v.any)
    {
        if (field.value("type", "") == "number")
        {
            if (!given.is_number())
            {
                error = "a number";
                return false;
            }
            const double d = given.get<double>();
            if ((field.contains("min") && d < field["min"].get<double>()) || (field.contains("max") && d > field["max"].get<double>()))
            {
                error = "a number from " + field.value("min", json(nullptr)).dump() + " to " + field.value("max", json(nullptr)).dump();
                return false;
            }
        }
        raw = given;
        return true;
    }
    for (const auto& [value, name] : v.entries)
        if (SameValue(value, given) || (given.is_string() && Lower(given.get<std::string>()) == Lower(name)))
        {
            raw = value;
            return true;
        }
    error = "one of the vocabulary's values (describe_patch with vocabularies lists them)";
    return false;
}

std::string FieldPath(const json& coll, const json& field, int index)
{
    const std::string path = field.value("path", "");
    if (path.empty() || path[0] == '/' || path.find('@') != std::string::npos) return Expand(path, index);
    return Expand(coll.value("item", "") + "/" + path, index);
}

bool IsFree(const SynthProfile& p, const PatchDoc& doc, const json& coll, int index)
{
    const json& empty = Child(coll, "empty");
    const json& fields = Child(coll, "fields");
    bool any = false;
    for (auto it = empty.begin(); it != empty.end(); ++it)
    {
        if (!fields.contains(it.key()) || !fields[it.key()].contains("values") || fields[it.key()]["values"].is_array()) continue;
        any = true;
        json raw;
        if (doc.Get(FieldPath(coll, fields[it.key()], index), raw) && !SameValue(raw, it.value())) return false;
    }
    (void)p;
    return any;
}

const json* Collection(const SynthProfile& p, const std::string& name, std::string& error)
{
    const json& colls = Child(p.j, "collections");
    if (colls.contains(name)) return &colls[name];
    std::string names;
    for (auto it = colls.begin(); it != colls.end(); ++it) names += (names.empty() ? "" : ", ") + it.key();
    error = "no collection \"" + name + "\" in the " + p.title + " profile; it has: " + (names.empty() ? "none" : names);
    return nullptr;
}

} // namespace

std::unique_ptr<PatchDoc> DecodePatch(const std::string& container, const std::vector<uint8_t>& state, std::string& error)
{
    if (container == "json") return DecodeJson(state, error);
    if (container == "juce-xml") return DecodeJuceXml(state, error);
    if (container.empty())
    {
        std::string ignored;
        if (auto d = DecodeJson(state, ignored)) return d;
        if (auto d = DecodeJuceXml(state, ignored)) return d;
        error = "Chameleon has no decoder for this state (neither JSON nor JUCE XML)";
        return nullptr;
    }
    error = "unknown container \"" + container + "\"";
    return nullptr;
}

bool ParseProfile(const std::string& text, SynthProfile& out, std::string& error)
{
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object())
    {
        error = "not JSON";
        return false;
    }
    if (j.value("schema", 0) != 1)
    {
        error = "not a schema 1 profile";
        return false;
    }
    if (!j.contains("id") || !j["id"].is_string() || !j.contains("container") || !j.contains("match"))
    {
        error = "a profile needs id, container and match";
        return false;
    }
    out.id = j["id"].get<std::string>();
    out.title = j.value("title", out.id);
    out.j = std::move(j);
    return true;
}

std::vector<SynthProfile> LoadProfiles(const std::string& overrideDir, std::vector<std::string>* problems)
{
    std::vector<SynthProfile> out;
    for (const EmbeddedFile& f : {embedded::ProfileVital(), embedded::ProfileOdin2()})
    {
        SynthProfile p;
        std::string error;
        if (ParseProfile(std::string(reinterpret_cast<const char*>(f.data), f.size), p, error))
        {
            p.source = "built-in";
            out.push_back(std::move(p));
        }
        else if (problems)
            problems->push_back("a built-in profile: " + error);
    }
    std::error_code ec;
    const auto dir = std::filesystem::u8path(overrideDir);
    if (overrideDir.empty() || !std::filesystem::is_directory(dir, ec)) return out;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (entry.path().extension() != ".json" || entry.file_size(ec) > 256 * 1024) continue;
        std::ifstream in(entry.path(), std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        SynthProfile p;
        std::string error;
        if (!ParseProfile(text.str(), p, error))
        {
            if (problems) problems->push_back(entry.path().u8string() + ": " + error);
            continue;
        }
        p.source = entry.path().u8string();
        auto same = std::find_if(out.begin(), out.end(), [&](const SynthProfile& x) { return x.id == p.id; });
        if (same != out.end()) *same = std::move(p);
        else out.push_back(std::move(p));
    }
    return out;
}

const SynthProfile* MatchProfile(const std::vector<SynthProfile>& profiles, const host::PluginDesc& d)
{
    const std::string format = host::FormatName(d.format);
    for (const auto& p : profiles)
    {
        const json& ids = p.j["match"].value(format, json::array());
        for (const auto& id : ids)
            if (id.is_string() && Lower(id.get<std::string>()) == Lower(d.id)) return &p;
    }
    return nullptr;
}

json ReadItem(const SynthProfile& p, const PatchDoc& doc, const std::string& collection, int index)
{
    std::string error;
    const json* coll = Collection(p, collection, error);
    if (!coll || index < 0 || index >= coll->value("count", 0)) return nullptr;
    json item = {{"index", index}};
    const json& fields = Child(*coll, "fields");
    for (auto it = fields.begin(); it != fields.end(); ++it)
    {
        json raw;
        if (!doc.Get(FieldPath(*coll, it.value(), index), raw)) continue;
        item[it.key()] = Display(VocabularyOf(p, doc, it.value()), raw);
    }
    return item;
}

json DescribePatch(const SynthProfile& p, const PatchDoc& doc, const DescribeOptions& o)
{
    json r = {{"profile", {{"id", p.id}, {"title", p.title}, {"source", p.source}}}};
    if (p.j.contains("version"))
    {
        json v;
        if (doc.Get(p.j["version"].value("path", ""), v)) r["synth_version"] = v;
    }
    json fields = json::object();
    const json& fdefs = Child(p.j, "fields");
    for (auto it = fdefs.begin(); it != fdefs.end(); ++it)
    {
        json v;
        if (doc.Get(it.value().value("path", ""), v)) fields[it.key()] = v;
    }
    r["fields"] = fields;
    json colls = json::object();
    const json& cdefs = Child(p.j, "collections");
    for (auto it = cdefs.begin(); it != cdefs.end(); ++it)
    {
        const json& c = it.value();
        json used = json::array();
        int free = 0;
        for (int i = 0; i < c.value("count", 0); ++i)
        {
            const bool isFree = IsFree(p, doc, c, i);
            free += isFree ? 1 : 0;
            if (!isFree || o.emptyItems) used.push_back(ReadItem(p, doc, it.key(), i));
        }
        json fieldNames = json::array();
        for (auto f = c["fields"].begin(); f != c["fields"].end(); ++f)
        {
            json fd = {{"name", f.key()}};
            if (f.value().contains("values")) fd["vocabulary"] = f.value()["values"];
            for (const char* k : {"type", "min", "max"})
                if (f.value().contains(k)) fd[k] = f.value()[k];
            fieldNames.push_back(fd);
        }
        colls[it.key()] = {{"title", c.value("title", it.key())}, {"description", c.value("description", "")}, {"slots", c.value("count", 0)},
                           {"free", free}, {"fields", fieldNames}, {"items", used}};
    }
    r["collections"] = colls;
    if (o.vocabularies)
    {
        json vocs = json::object();
        const std::string q = Lower(o.vocabularyQuery);
        const json& vdefs = Child(p.j, "vocabularies");
        for (auto it = vdefs.begin(); it != vdefs.end(); ++it)
        {
            const Vocabulary v = VocabularyOf(p, doc, json{{"values", it.key()}});
            json names = json::array();
            for (const auto& [value, name] : v.entries)
                if (q.empty() || Lower(name).find(q) != std::string::npos) names.push_back(name);
            vocs[it.key()] = names;
        }
        r["vocabularies"] = vocs;
    }
    if (p.j.contains("assets")) r["assets"] = DescribeAssets(p, doc);
    if (p.j.contains("hints")) r["hints"] = p.j["hints"];
    return r;
}

bool EditCollection(const SynthProfile& p, PatchDoc& doc, const ItemEdit& e, int& index, std::string& error)
{
    const json* coll = Collection(p, e.collection, error);
    if (!coll) return false;
    const int count = coll->value("count", 0);
    index = e.index;
    if (index < 0)
    {
        for (int i = 0; i < count && index < 0; ++i)
            if (IsFree(p, doc, *coll, i)) index = i;
        if (index < 0)
        {
            error = "all " + std::to_string(count) + " " + e.collection + " slots are used: give an index to replace one";
            return false;
        }
    }
    if (index >= count)
    {
        error = "index goes from 0 to " + std::to_string(count - 1);
        return false;
    }
    const json& fields = Child(*coll, "fields");
    // check everything before changing anything
    std::vector<std::pair<std::string, json>> writes;
    if (e.clear || e.index < 0)
    {
        const json& empty = Child(*coll, "empty");
        for (auto it = empty.begin(); it != empty.end(); ++it)
            if (fields.contains(it.key())) writes.emplace_back(FieldPath(*coll, fields[it.key()], index), it.value());
    }
    if (e.set.is_object())
        for (auto it = e.set.begin(); it != e.set.end(); ++it)
        {
            if (!fields.contains(it.key()))
            {
                std::string names;
                for (auto f = fields.begin(); f != fields.end(); ++f) names += (names.empty() ? "" : ", ") + f.key();
                error = "no field \"" + it.key() + "\" in " + e.collection + "; it has: " + names;
                return false;
            }
            json raw;
            std::string want;
            if (!ToRaw(VocabularyOf(p, doc, fields[it.key()]), fields[it.key()], it.value(), raw, want))
            {
                error = it.key() + " = " + it.value().dump() + " does not fit: it is " + want;
                return false;
            }
            writes.emplace_back(FieldPath(*coll, fields[it.key()], index), raw);
        }
    if (writes.empty())
    {
        error = "nothing to change: give \"set\" or \"clear\"";
        return false;
    }
    for (const auto& [path, value] : writes)
    {
        json now;
        // keep the type the state has (Odin writes codes as numbers in text)
        json v = value;
        if (doc.Get(path, now) && now.is_number() && v.is_number_integer() && now.is_number_float()) v = v.get<double>();
        if (!doc.Set(path, v))
        {
            error = "the state has nothing at " + path + " (the profile does not fit this version of " + p.title + "?)";
            return false;
        }
    }
    return true;
}

bool ItemMatches(const SynthProfile& p, const PatchDoc& doc, const ItemEdit& e, int index)
{
    std::string error;
    const json* coll = Collection(p, e.collection, error);
    if (!coll) return false;
    const json& fields = Child(*coll, "fields");
    if (!e.set.is_object()) return true;
    for (auto it = e.set.begin(); it != e.set.end(); ++it)
    {
        json raw, want;
        std::string ignored;
        if (!doc.Get(FieldPath(*coll, fields[it.key()], index), raw)) return false;
        if (!ToRaw(VocabularyOf(p, doc, fields[it.key()]), fields[it.key()], it.value(), want, ignored)) return false;
        if (!SameValue(raw, want)) return false;
    }
    return true;
}

// ------------------------------------------------------------------------------------------ assets

namespace
{

const json* AssetKind(const SynthProfile& p, const std::string& kind, std::string& error)
{
    const json& kinds = Child(p.j, "assets");
    if (kinds.contains(kind)) return &kinds[kind];
    std::string names;
    for (auto it = kinds.begin(); it != kinds.end(); ++it) names += (names.empty() ? "" : ", ") + it.key();
    error = "no asset kind \"" + kind + "\" in the " + p.title + " profile; it has: " + (names.empty() ? "none" : names);
    return nullptr;
}

/// The values at a JSON Pointer whose tokens may be "*" (every element or member).
void Walk(const json& node, const std::vector<std::string>& tokens, size_t at, std::vector<const json*>& out)
{
    if (at == tokens.size())
    {
        out.push_back(&node);
        return;
    }
    const std::string& t = tokens[at];
    if (t == "*")
    {
        if (node.is_array() || node.is_object())
            for (const auto& child : node) Walk(child, tokens, at + 1, out);
        return;
    }
    if (node.is_object() && node.contains(t)) Walk(node[t], tokens, at + 1, out);
    else if (node.is_array() && !t.empty() && std::all_of(t.begin(), t.end(), ::isdigit))
    {
        const size_t i = std::stoul(t);
        if (i < node.size()) Walk(node[i], tokens, at + 1, out);
    }
}

std::vector<const json*> Select(const json& root, const std::string& pointer)
{
    std::vector<std::string> tokens;
    for (size_t at = pointer.empty() ? std::string::npos : 0; at != std::string::npos;)
    {
        const size_t next = pointer.find('/', at + 1);
        if (at > 0 || pointer[0] == '/')
        {
            std::string t = pointer.substr(at + 1, next == std::string::npos ? std::string::npos : next - at - 1);
            for (size_t k = t.find("~1"); k != std::string::npos; k = t.find("~1", k)) t.replace(k, 2, "/");
            for (size_t k = t.find("~0"); k != std::string::npos; k = t.find("~0", k)) t.replace(k, 2, "~");
            tokens.push_back(t);
        }
        at = next;
    }
    std::vector<const json*> out;
    Walk(root, tokens, 0, out);
    return out;
}

/// "{documents}", "{appdata}", "{home}" in a profile's folder names.
std::string ExpandFolder(std::string path)
{
    auto env = [](const char* name) -> std::string {
#ifdef _WIN32
        // UTF-8, not the ANSI code page: a user folder may have any characters
        wchar_t buf[2048];
        const std::wstring wide(name, name + std::strlen(name));
        const DWORD len = GetEnvironmentVariableW(wide.c_str(), buf, 2048);
        return len > 0 && len < 2048 ? std::filesystem::path(std::wstring(buf, len)).u8string() : std::string();
#else
        const char* v = std::getenv(name);
        return v ? v : "";
#endif
    };
#ifdef _WIN32
    const std::string home = env("USERPROFILE"), appdata = env("APPDATA"), documents = home.empty() ? "" : home + "\\Documents";
#elif defined(__APPLE__)
    const std::string home = env("HOME"), appdata = home + "/Library", documents = home + "/Documents";
#else
    const std::string home = env("HOME"), appdata = env("XDG_CONFIG_HOME").empty() ? home + "/.config" : env("XDG_CONFIG_HOME"),
                      documents = home + "/Documents";
#endif
    for (const auto& [key, value] : {std::pair<std::string, std::string>{"{home}", home}, {"{appdata}", appdata}, {"{documents}", documents}})
    {
        const size_t at = path.find(key);
        if (at == std::string::npos) continue;
        if (value.empty()) return {};
        path.replace(at, key.size(), value);
    }
    return path;
}

bool ReadFile(const std::filesystem::path& path, std::string& text, uintmax_t maxBytes)
{
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size > maxBytes) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

std::vector<std::filesystem::path> LibraryRoots(const json& library)
{
    std::vector<std::filesystem::path> roots;
    std::error_code ec;
    for (const auto& r : Child(library, "roots").is_array() ? library["roots"] : json::array())
    {
        std::string folder;
        if (r.contains("config"))
        {
            const std::string config = ExpandFolder(r.value("config", ""));
            std::string text;
            if (config.empty() || !ReadFile(std::filesystem::u8path(config), text, 1 << 20)) continue;
            const json c = json::parse(text, nullptr, false);
            const auto found = c.is_discarded() ? std::vector<const json*>{} : Select(c, r.value("key", ""));
            if (found.empty() || !found[0]->is_string()) continue;
            folder = found[0]->get<std::string>();
        }
        else
            folder = ExpandFolder(r.value("folder", ""));
        if (folder.empty()) continue;
        const auto path = std::filesystem::u8path(folder);
        if (!std::filesystem::is_directory(path, ec)) continue;
        const auto canonical = std::filesystem::weakly_canonical(path, ec);
        if (std::find(roots.begin(), roots.end(), canonical) == roots.end()) roots.push_back(canonical);
    }
    return roots;
}

/// The assets a library file holds: (index inside the file or -1, the asset)
std::vector<std::pair<int, json>> AssetsInFile(const std::filesystem::path& file, const std::string& pointer)
{
    std::vector<std::pair<int, json>> out;
    std::string text;
    if (!ReadFile(file, text, 64u << 20)) return out;
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded()) return out;
    const bool many = pointer.find('*') != std::string::npos;
    int k = 0;
    for (const json* a : Select(j, pointer))
    {
        if (a->is_object()) out.emplace_back(many ? k : -1, *a);
        ++k;
    }
    return out;
}

/// Summaries of a library file's assets, kept while the file is unchanged.
struct CachedFile
{
    std::filesystem::file_time_type time;
    uintmax_t size = 0;
    std::vector<std::pair<int, json>> summaries;
};
std::mutex g_cacheMutex;
std::map<std::string, CachedFile> g_cache;

const std::vector<std::pair<int, json>>& CachedSummaries(const SynthProfile& p, const std::string& kind, const std::filesystem::path& file,
                                                         const std::string& pointer)
{
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(file, ec);
    const uintmax_t size = std::filesystem::file_size(file, ec);
    const std::string key = p.id + "|" + kind + "|" + pointer + "|" + file.u8string();
    std::lock_guard<std::mutex> lock(g_cacheMutex);
    CachedFile& c = g_cache[key];
    if (c.time != time || c.size != size || c.summaries.empty())
    {
        c.time = time;
        c.size = size;
        c.summaries.clear();
        for (auto& [k, asset] : AssetsInFile(file, pointer)) c.summaries.emplace_back(k, AssetSummary(p, kind, asset));
    }
    return c.summaries;
}

std::string SlotKey(const std::string& s)
{
    std::string out;
    for (const char c : s)
        if (std::isalnum(static_cast<unsigned char>(c))) out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64(const uint8_t* data, size_t size)
{
    std::string out;
    out.reserve((size + 2) / 3 * 4);
    for (size_t i = 0; i < size; i += 3)
    {
        const uint32_t v = uint32_t(data[i]) << 16 | (i + 1 < size ? uint32_t(data[i + 1]) << 8 : 0) | (i + 2 < size ? data[i + 2] : 0);
        out += kBase64[v >> 18 & 63];
        out += kBase64[v >> 12 & 63];
        out += i + 1 < size ? kBase64[v >> 6 & 63] : '=';
        out += i + 2 < size ? kBase64[v & 63] : '=';
    }
    return out;
}

/// One frame of a generated wavetable: harmonics, a shape or samples, at the frame size.
bool MakeFrame(const json& f, size_t n, std::vector<float>& out, std::string& error)
{
    const double pi = 3.14159265358979323846;
    out.assign(n, 0.0f);
    const int kinds = int(f.contains("harmonics")) + int(f.contains("shape")) + int(f.contains("samples"));
    if (kinds != 1)
    {
        error = "each frame has one of \"harmonics\" (amplitudes of harmonics 1, 2, 3...), \"shape\" or \"samples\"";
        return false;
    }
    if (f.contains("harmonics"))
    {
        const json& h = f["harmonics"];
        const json phases = f.value("phases_deg", json::array());
        if (!h.is_array() || h.empty() || h.size() > n / 2)
        {
            error = "harmonics is a list of 1 to " + std::to_string(n / 2) + " amplitudes";
            return false;
        }
        for (size_t k = 0; k < h.size(); ++k)
        {
            if (!h[k].is_number())
            {
                error = "harmonics are numbers";
                return false;
            }
            const double a = h[k].get<double>();
            if (a == 0) continue;
            const double ph = k < phases.size() && phases[k].is_number() ? phases[k].get<double>() * pi / 180 : 0;
            for (size_t i = 0; i < n; ++i) out[i] += float(a * std::sin(2 * pi * double(k + 1) * double(i) / double(n) + ph));
        }
    }
    else if (f.contains("shape"))
    {
        const std::string shape = Lower(f["shape"].is_string() ? f["shape"].get<std::string>() : "");
        const double width = std::clamp(f.value("width", 0.5), 0.01, 0.99);
        for (size_t i = 0; i < n; ++i)
        {
            const double t = double(i) / double(n);
            double v = 0;
            if (shape == "sine") v = std::sin(2 * pi * t);
            else if (shape == "saw") v = 2 * t - 1;
            else if (shape == "square") v = t < 0.5 ? 1 : -1;
            else if (shape == "pulse") v = t < width ? 1 : -1;
            else if (shape == "triangle") v = t < 0.25 ? 4 * t : t < 0.75 ? 2 - 4 * t : 4 * t - 4;
            else
            {
                error = "shape is sine, saw, square, triangle or pulse (with width 0..1)";
                return false;
            }
            out[i] = float(v);
        }
    }
    else
    {
        const json& s = f["samples"];
        if (!s.is_array() || s.size() < 2 || s.size() > 65536)
        {
            error = "samples is a list of 2 to 65536 numbers: one cycle";
            return false;
        }
        for (size_t i = 0; i < n; ++i)
        {
            const double x = double(i) * double(s.size()) / double(n);
            const size_t a = size_t(x) % s.size(), b = (a + 1) % s.size();
            if (!s[a].is_number() || !s[b].is_number())
            {
                error = "samples are numbers";
                return false;
            }
            const double fr = x - std::floor(x);
            out[i] = float(s[a].get<double>() * (1 - fr) + s[b].get<double>() * fr);
        }
    }
    double mean = 0;
    for (const float v : out) mean += v;
    mean /= double(n);
    float peak = 0;
    for (float& v : out)
    {
        v = float(v - mean);
        peak = std::max(peak, std::fabs(v));
    }
    if (peak > 0)
        for (float& v : out) v /= peak;
    return true;
}

/// The template with each string "{key}" replaced by vars[key].
json Fill(const json& t, const json& vars)
{
    if (t.is_string())
    {
        const std::string s = t.get<std::string>();
        if (s.size() > 2 && s.front() == '{' && s.back() == '}' && vars.contains(s.substr(1, s.size() - 2))) return vars[s.substr(1, s.size() - 2)];
        return t;
    }
    if (t.is_array())
    {
        json out = json::array();
        for (const auto& x : t) out.push_back(Fill(x, vars));
        return out;
    }
    if (t.is_object())
    {
        json out = json::object();
        for (auto it = t.begin(); it != t.end(); ++it) out[it.key()] = Fill(it.value(), vars);
        return out;
    }
    return t;
}

} // namespace

json AssetSummary(const SynthProfile& p, const std::string& kind, const json& asset)
{
    std::string error;
    const json* k = AssetKind(p, kind, error);
    json out = json::object();
    if (!k) return out;
    const json& summary = Child(*k, "summary");
    for (auto it = summary.begin(); it != summary.end(); ++it)
    {
        std::string pointer = it.value().get<std::string>();
        const bool count = !pointer.empty() && pointer[0] == '#';
        if (count) pointer.erase(0, 1);
        const auto found = Select(asset, pointer);
        if (count) out[it.key()] = found.size();
        else if (pointer.find('*') != std::string::npos)
        {
            json list = json::array();
            for (const json* v : found)
                if (std::find(list.begin(), list.end(), *v) == list.end()) list.push_back(*v);
            out[it.key()] = list;
        }
        else if (!found.empty())
            out[it.key()] = *found[0];
    }
    return out;
}

json DescribeAssets(const SynthProfile& p, const PatchDoc& doc)
{
    json out = json::object();
    const json& kinds = Child(p.j, "assets");
    for (auto it = kinds.begin(); it != kinds.end(); ++it)
    {
        json slots = json::object();
        const json& defs = Child(it.value(), "slots");
        for (auto s = defs.begin(); s != defs.end(); ++s)
        {
            json asset;
            slots[s.key()] = doc.Get(s.value().get<std::string>(), asset) ? AssetSummary(p, it.key(), asset) : json(nullptr);
        }
        json k = {{"title", it.value().value("title", it.key())}, {"description", it.value().value("description", "")}, {"slots", slots}};
        k["library"] = it.value().contains("library");
        k["generator"] = it.value().contains("generator");
        out[it.key()] = k;
    }
    return out;
}

std::vector<AssetEntry> ListAssetLibrary(const SynthProfile& p, const std::string& kind, const std::string& query,
                                         std::vector<std::string>* folders, std::string& error)
{
    std::vector<AssetEntry> out;
    const json* k = AssetKind(p, kind, error);
    if (!k) return out;
    if (!k->contains("library"))
    {
        error = "the " + p.title + " profile has no library of " + kind;
        return out;
    }
    const json& library = (*k)["library"];
    const json skip = library.value("skip_names", json::array());
    const std::string q = Lower(query);
    std::set<std::string> seen; // name and keyframes: the same asset saved in many presets
    for (const auto& root : LibraryRoots(library))
    {
        if (folders) folders->push_back(root.u8string());
        std::error_code ec;
        std::vector<std::filesystem::path> files;
        for (auto it = std::filesystem::recursive_directory_iterator(root, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator() && files.size() < 20000; it.increment(ec))
            if (it->is_regular_file(ec)) files.push_back(it->path());
        std::sort(files.begin(), files.end());
        for (const auto& spec : Child(library, "files").is_array() ? library["files"] : json::array())
        {
            const std::string ext = Lower(spec.value("extension", ""));
            for (const auto& file : files)
            {
                if (Lower(file.extension().u8string()) != ext) continue;
                const std::string rel = file.lexically_relative(root).generic_u8string();
                for (const auto& [index, cached] : CachedSummaries(p, kind, file, spec.value("path", "")))
                {
                    json summary = cached;
                    if (!summary.contains("name") || summary["name"] == "") // unnamed: the file's name
                        summary["name"] = file.stem().u8string() + (index < 0 ? "" : " " + std::to_string(index + 1));
                    const std::string name = summary.value("name", "");
                    if (std::find(skip.begin(), skip.end(), json(name)) != skip.end()) continue;
                    if (!q.empty() && Lower(name + " " + rel).find(q) == std::string::npos) continue;
                    if (!seen.insert(name + "|" + summary.value("keyframes", json(0)).dump()).second) continue;
                    AssetEntry e;
                    e.id = index < 0 ? rel : rel + "#" + std::to_string(index);
                    e.summary = summary;
                    out.push_back(std::move(e));
                }
            }
        }
    }
    return out;
}

bool LoadLibraryAsset(const SynthProfile& p, const std::string& kind, const std::string& id, json& asset, std::string& error)
{
    const json* k = AssetKind(p, kind, error);
    if (!k) return false;
    if (!k->contains("library"))
    {
        error = "the " + p.title + " profile has no library of " + kind;
        return false;
    }
    const json& library = (*k)["library"];
    std::string rel = id;
    int index = -1;
    const size_t hash = id.rfind('#');
    if (hash != std::string::npos && hash + 1 < id.size() && std::all_of(id.begin() + long(hash) + 1, id.end(), ::isdigit))
    {
        rel = id.substr(0, hash);
        index = std::stoi(id.substr(hash + 1));
    }
    if (rel.find("..") != std::string::npos)
    {
        error = "a library id is a path inside the library";
        return false;
    }
    for (const auto& root : LibraryRoots(library))
    {
        const auto file = root / std::filesystem::u8path(rel);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(file, ec)) continue;
        for (const auto& spec : Child(library, "files").is_array() ? library["files"] : json::array())
        {
            if (Lower(file.extension().u8string()) != Lower(spec.value("extension", ""))) continue;
            for (auto& [k2, a] : AssetsInFile(file, spec.value("path", "")))
                if (k2 == index)
                {
                    asset = std::move(a);
                    return true;
                }
        }
    }
    error = "no " + kind + " \"" + id + "\" in the library (list_assets gives the ids)";
    return false;
}

bool GenerateAsset(const SynthProfile& p, const std::string& kind, const json& spec, json& asset, std::string& error)
{
    const json* k = AssetKind(p, kind, error);
    if (!k) return false;
    if (!k->contains("generator"))
    {
        error = "the " + p.title + " profile cannot make " + kind;
        return false;
    }
    const json& g = (*k)["generator"];
    if (g.value("codec", "") != "frames-f32-base64")
    {
        error = "unknown generator codec \"" + g.value("codec", "") + "\"";
        return false;
    }
    const size_t n = size_t(g.value("frame_size", 2048));
    const int positions = g.value("positions", 257);
    const json& frames = spec.contains("frames") ? spec["frames"] : json();
    if (!frames.is_array() || frames.empty() || int(frames.size()) > positions)
    {
        error = "frames is a list of 1 to " + std::to_string(positions) + " frames";
        return false;
    }
    const json& morphs = Child(g, "morph");
    const std::string morph = spec.value("morph", "smooth");
    if (!morphs.contains(morph))
    {
        std::string names;
        for (auto it = morphs.begin(); it != morphs.end(); ++it) names += (names.empty() ? "" : ", ") + it.key();
        error = "morph is one of: " + names;
        return false;
    }
    const std::string posKey = Child(g, "keyframe").value("position", "position"), dataKey = Child(g, "keyframe").value("data", "data");
    json keyframes = json::array();
    int last = -1;
    for (size_t i = 0; i < frames.size(); ++i)
    {
        const json& f = frames[i];
        if (!f.is_object())
        {
            error = "a frame is an object";
            return false;
        }
        const int at = f.contains("position") ? f["position"].get<int>()
                                              : frames.size() == 1 ? 0 : int(std::lround(double(i) * (positions - 1) / double(frames.size() - 1)));
        if (at <= last || at >= positions)
        {
            error = "frame positions go up, from 0 to " + std::to_string(positions - 1);
            return false;
        }
        last = at;
        std::vector<float> samples;
        std::string why;
        if (!MakeFrame(f, n, samples, why))
        {
            error = "frame " + std::to_string(i) + ": " + why;
            return false;
        }
        std::vector<uint8_t> bytes(samples.size() * 4);
        for (size_t s = 0; s < samples.size(); ++s)
        {
            uint32_t v = 0;
            std::memcpy(&v, &samples[s], 4);
            for (int b = 0; b < 4; ++b) bytes[s * 4 + size_t(b)] = uint8_t(v >> (8 * b));
        }
        keyframes.push_back({{posKey, at}, {dataKey, Base64(bytes.data(), bytes.size())}});
    }
    json vars = morphs[morph];
    vars["keyframes"] = keyframes;
    std::string name = spec.value("name", "Chameleon");
    if (name.size() > 100) name.resize(100);
    vars["name"] = name;
    asset = Fill(Child(g, "template"), vars);
    return true;
}

bool SetAsset(const SynthProfile& p, PatchDoc& doc, const std::string& kind, const std::string& slot, const json& asset, std::string& slotName,
              std::string& error)
{
    const json* k = AssetKind(p, kind, error);
    if (!k) return false;
    const json& slots = Child(*k, "slots");
    const std::string want = SlotKey(slot);
    std::string names;
    for (auto it = slots.begin(); it != slots.end(); ++it)
    {
        const std::string key = SlotKey(it.key());
        names += (names.empty() ? "" : ", ") + it.key();
        const bool digitMatch = !want.empty() && std::all_of(want.begin(), want.end(), ::isdigit) && key.size() > want.size() &&
                                key.compare(key.size() - want.size(), want.size(), want) == 0 && !std::isdigit(static_cast<unsigned char>(key[key.size() - want.size() - 1]));
        if (key != want && !digitMatch) continue;
        if (!asset.is_object())
        {
            error = "an asset is a JSON object";
            return false;
        }
        if (!doc.Set(it.value().get<std::string>(), asset))
        {
            error = "the state has nothing at " + it.value().get<std::string>();
            return false;
        }
        slotName = it.key();
        return true;
    }
    error = "no slot \"" + slot + "\"; " + kind + " slots: " + names;
    return false;
}

bool ValuesMatch(const json& a, const json& b) { return SameValue(a, b); }

bool DecodeBase64(const std::string& text, std::vector<uint8_t>& out)
{
    out.clear();
    out.reserve(text.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (const char c : text)
    {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
        const char* at = std::strchr(kBase64, c);
        if (!at || c == 0) return false;
        acc = acc << 6 | uint32_t(at - kBase64);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(uint8_t(acc >> bits));
        }
    }
    return true;
}

namespace
{

json ShortenJson(const json& v, size_t maxString)
{
    if (v.is_string() && v.get_ref<const std::string&>().size() > maxString)
        return "<" + std::to_string(v.get_ref<const std::string&>().size()) + " characters>";
    if (v.is_array())
    {
        json out = json::array();
        for (const auto& x : v) out.push_back(ShortenJson(x, maxString));
        return out;
    }
    if (v.is_object())
    {
        json out = json::object();
        for (auto it = v.begin(); it != v.end(); ++it) out[it.key()] = ShortenJson(it.value(), maxString);
        return out;
    }
    return v;
}

/// v to a multiple of step (1e-4, 1e-3, 1), as the nearest double to that decimal
double Round(double v, double step)
{
    const double k = std::round(1 / step);
    return std::round(v * k) / k;
}

/// One decoded frame as an assistant reads it.
json DescribeFrame(const std::vector<float>& x, const AssetReadOptions& o)
{
    const double pi = 3.14159265358979323846;
    const size_t n = x.size();
    double sum = 0, sq = 0, peak = 0;
    for (const float v : x)
    {
        sum += v;
        sq += double(v) * v;
        peak = std::max(peak, double(std::fabs(v)));
    }
    json amps = json::array(), phases = json::array(), points = json::array();
    const int harmonics = std::clamp(o.harmonics, 0, int(n / 2));
    for (int h = 1; h <= harmonics; ++h)
    {
        double c = 0, s = 0;
        for (size_t i = 0; i < n; ++i)
        {
            const double t = 2 * pi * double(h) * double(i) / double(n);
            c += x[i] * std::cos(t);
            s += x[i] * std::sin(t);
        }
        // x = a sin(t + phase): s = a cos(phase) n/2, c = a sin(phase) n/2
        const double a = 2.0 / double(n) * std::sqrt(c * c + s * s);
        amps.push_back(Round(a, 1e-4));
        phases.push_back(a < 1e-4 ? 0.0 : Round(std::atan2(c, s) * 180 / pi, 1));
    }
    const int count = std::clamp(o.points, 0, int(n));
    for (int i = 0; i < count; ++i) points.push_back(Round(x[size_t(i) * n / size_t(count)], 1e-3));
    json f = {{"peak", Round(peak, 1e-4)}, {"rms", Round(std::sqrt(sq / double(n)), 1e-4)}, {"dc", Round(sum / double(n), 1e-4)}};
    if (harmonics > 0)
    {
        f["harmonics"] = amps;
        f["phases_deg"] = phases;
    }
    if (count > 0) f["shape"] = points;
    return f;
}

} // namespace

json ReadAsset(const SynthProfile& p, const std::string& kind, const json& asset, const AssetReadOptions& o, std::string& error)
{
    const json* k = AssetKind(p, kind, error);
    if (!k) return nullptr;
    json out = {{"summary", AssetSummary(p, kind, asset)}};
    const json& fr = Child(*k, "frames");
    if (fr.empty())
    {
        out["asset"] = ShortenJson(asset, 200);
        return out;
    }
    if (fr.value("codec", "") != "f32-base64")
    {
        error = "unknown frames codec \"" + fr.value("codec", "") + "\"";
        return nullptr;
    }
    const size_t n = size_t(fr.value("frame_size", 2048));
    const std::string dataKey = fr.value("data", "data"), posKey = fr.value("position", "position");
    json comps = json::array();
    int shown = 0;
    for (const json* comp : Select(asset, fr.value("components", "")))
    {
        json c = json::object();
        for (auto it = comp->begin(); it != comp->end(); ++it)
            if (it.key() != "keyframes") c[it.key()] = ShortenJson(it.value(), 200);
        const json& kfs = Child(*comp, "keyframes").is_array() ? (*comp)["keyframes"] : json::array();
        const bool waves = std::any_of(kfs.begin(), kfs.end(), [&](const json& kf) { return kf.is_object() && kf.contains(dataKey); });
        if (!waves)
        {
            c["keyframes"] = ShortenJson(kfs, 200);
            comps.push_back(c);
            continue;
        }
        json frames = json::array();
        for (size_t i = 0; i < kfs.size(); ++i)
        {
            if (!o.frames.empty() && std::find(o.frames.begin(), o.frames.end(), int(i)) == o.frames.end()) continue;
            if (o.frames.empty() && shown >= 64)
            {
                out["note"] = "only the first 64 frames: give frames to see others";
                break;
            }
            const json& kf = kfs[i];
            json f = {{"index", i}, {"position", kf.value(posKey, json(nullptr))}};
            std::vector<uint8_t> bytes;
            if (!kf.contains(dataKey) || !kf[dataKey].is_string() || !DecodeBase64(kf[dataKey].get<std::string>(), bytes) || bytes.size() != n * 4)
                f["error"] = "no waveform of " + std::to_string(n) + " float32 here";
            else
            {
                std::vector<float> x(n);
                for (size_t s = 0; s < n; ++s)
                {
                    const uint32_t v = uint32_t(bytes[s * 4]) | uint32_t(bytes[s * 4 + 1]) << 8 | uint32_t(bytes[s * 4 + 2]) << 16 | uint32_t(bytes[s * 4 + 3]) << 24;
                    std::memcpy(&x[s], &v, 4);
                }
                f.update(DescribeFrame(x, o));
            }
            frames.push_back(f);
            ++shown;
        }
        c["keyframe_count"] = kfs.size();
        c["frames"] = frames;
        comps.push_back(c);
    }
    out["components"] = comps;
    return out;
}

bool GetAsset(const SynthProfile& p, const PatchDoc& doc, const std::string& kind, const std::string& slot, json& asset, std::string& slotName,
              std::string& error)
{
    const json* k = AssetKind(p, kind, error);
    if (!k) return false;
    const json& slots = Child(*k, "slots");
    const std::string want = SlotKey(slot);
    std::string names;
    for (auto it = slots.begin(); it != slots.end(); ++it)
    {
        const std::string key = SlotKey(it.key());
        names += (names.empty() ? "" : ", ") + it.key();
        const bool digitMatch = !want.empty() && std::all_of(want.begin(), want.end(), ::isdigit) && key.size() > want.size() &&
                                key.compare(key.size() - want.size(), want.size(), want) == 0 && !std::isdigit(static_cast<unsigned char>(key[key.size() - want.size() - 1]));
        if (key != want && !digitMatch) continue;
        slotName = it.key();
        if (doc.Get(it.value().get<std::string>(), asset)) return true;
        error = "the state has nothing at " + it.value().get<std::string>();
        return false;
    }
    error = "no slot \"" + slot + "\"; " + kind + " slots: " + names;
    return false;
}

bool AssetSlotPath(const SynthProfile& p, const std::string& kind, const std::string& slot, std::string& path, std::string& slotName,
                   std::string& error)
{
    const json* k = AssetKind(p, kind, error);
    if (!k) return false;
    const json& slots = Child(*k, "slots");
    const std::string want = SlotKey(slot);
    std::string names;
    for (auto it = slots.begin(); it != slots.end(); ++it)
    {
        const std::string key = SlotKey(it.key());
        names += (names.empty() ? "" : ", ") + it.key();
        const bool digitMatch = !want.empty() && std::all_of(want.begin(), want.end(), ::isdigit) && key.size() > want.size() &&
                                key.compare(key.size() - want.size(), want.size(), want) == 0 && !std::isdigit(static_cast<unsigned char>(key[key.size() - want.size() - 1]));
        if (key != want && !digitMatch && !(slots.size() == 1 && want.empty())) continue;
        slotName = it.key();
        path = it.value().get<std::string>();
        return true;
    }
    error = "no slot \"" + slot + "\"; " + kind + " slots: " + names;
    return false;
}

bool BypassValues(const SynthProfile& p, const std::string& group, std::vector<std::pair<std::string, json>>& values, std::string& error)
{
    const json& groups = Child(p.j, "bypass");
    if (groups.contains(group) && groups[group].is_object())
    {
        for (auto it = groups[group].begin(); it != groups[group].end(); ++it) values.emplace_back(it.key(), it.value());
        return true;
    }
    std::string names;
    for (auto it = groups.begin(); it != groups.end(); ++it) names += (names.empty() ? "" : ", ") + it.key();
    error = "no bypass group \"" + group + "\" in the " + p.title + " profile; it has: " + (names.empty() ? "none" : names);
    return false;
}

} // namespace scc
