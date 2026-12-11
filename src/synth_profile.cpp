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
#include <sstream>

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

    std::string Dump(const std::string& path, size_t maxChars) const override
    {
        const ojson* v = Find(path);
        if (!v) return "(nothing at " + path + ")";
        return Cut(v->dump(1, ' ', false, ojson::error_handler_t::replace), maxChars);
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

    std::string Dump(const std::string& path, size_t maxChars) const override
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

} // namespace scc
