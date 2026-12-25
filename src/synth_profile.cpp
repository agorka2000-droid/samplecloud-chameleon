#include "synth_profile.h"

#include "embedded_files.h"

#include <algorithm>
#include <cctype>
#include <chrono>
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

/// How XML text sits in a synth's state.
enum class XmlWrap
{
    Bare,      ///< the text alone
    JuceBlock, ///< "VC2!", length, text, NUL (JUCE's copyXmlToBinary)
    Surge,     ///< Surge XT: "sub3", the XML's size, 6 wavetable sizes (32 bytes), XML, wavetables
};

class XmlDoc final : public PatchDoc
{
public:
    XmlDoc(std::string xml, XmlWrap wrap, std::string head, std::string trail)
        : m_xml(std::move(xml)), m_wrap(wrap), m_head(std::move(head)), m_trail(std::move(trail))
    {
        m_container = wrap == XmlWrap::Surge ? "surge" : "juce-xml";
    }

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
        if (m_wrap == XmlWrap::JuceBlock)
        {
            const uint32_t len = uint32_t(m_xml.size() + 1);
            out = "VC2!";
            for (int i = 0; i < 4; ++i) out += static_cast<char>(len >> (8 * i));
            out += m_xml;
            out += '\0';
        }
        else if (m_wrap == XmlWrap::Surge)
        {
            out = m_head; // the wavetable sizes stay: the wavetables after the XML are kept as they are
            const uint32_t len = uint32_t(m_xml.size());
            for (int i = 0; i < 4; ++i) out[4 + i] = static_cast<char>(len >> (8 * i));
            out += m_xml;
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
        // the whole element, with what it holds (Surge's routes are inside their parameter)
        for (const Node& n : Nodes())
            if (n.begin == tagBegin) return Cut(m_xml.substr(n.begin, n.end - n.begin), maxChars);
        return Cut(m_xml.substr(tagBegin, tagEnd - tagBegin + 1), maxChars);
    }

    std::vector<std::string> NumericKeys(const std::string&) const override { return {}; }

    std::vector<StateElement> Elements(const std::string& tag, const std::string& within, bool direct) const override
    {
        std::vector<StateElement> out;
        const auto nodes = Nodes();
        for (const int i : Inside(nodes, within, tag, direct))
        {
            const Node& n = nodes[size_t(i)];
            StateElement e{n.tag, n.parent >= 0 ? nodes[size_t(n.parent)].tag : std::string(), json::object()};
            for (const auto& [name, raw] : Attrs(n)) e.attrs[name] = AttrValue(raw);
            out.push_back(std::move(e));
        }
        return out;
    }

    bool AddElement(const std::string& within, const std::string& parent, const std::string& tag,
                    const std::vector<std::pair<std::string, json>>& attrs) override
    {
        const auto nodes = Nodes();
        const auto parents = Inside(nodes, within, parent, false);
        if (parents.empty()) return false;
        const Node& p = nodes[size_t(parents[0])];
        std::string el = "<" + tag;
        for (const auto& [name, value] : attrs) el += " " + name + "=\"" + AttrText(value) + "\"";
        el += " />";
        if (p.selfClosing)
        {
            // <p a="1" /> -> <p a="1">el</p>
            size_t close = p.startEnd; // at '>'
            size_t slash = close;
            while (slash > p.begin && m_xml[slash] != '/') --slash;
            size_t keep = slash;
            while (keep > p.begin && std::isspace(static_cast<unsigned char>(m_xml[keep - 1]))) --keep;
            m_xml.replace(keep, close + 1 - keep, ">" + el + "</" + p.tag + ">");
        }
        else
            m_xml.insert(p.closeBegin, el);
        return true;
    }

    bool SetElementAttr(const std::string& within, const std::string& tag, int ordinal, const std::string& attr, const json& value) override
    {
        const auto nodes = Nodes();
        const auto found = Inside(nodes, within, tag, false);
        if (ordinal < 0 || size_t(ordinal) >= found.size()) return false;
        const Node& n = nodes[size_t(found[size_t(ordinal)])];
        size_t b = 0, e = 0;
        if (Attr(n.begin, n.startEnd, attr, b, e))
            m_xml.replace(b, e - b, AttrText(value));
        else
        {
            size_t at = n.startEnd;
            if (n.selfClosing)
                while (at > n.begin && m_xml[at] != '/') --at;
            while (at > n.begin && std::isspace(static_cast<unsigned char>(m_xml[at - 1]))) --at;
            m_xml.insert(at, " " + attr + "=\"" + AttrText(value) + "\"");
        }
        return true;
    }

    bool RemoveElement(const std::string& within, const std::string& tag, int ordinal) override
    {
        const auto nodes = Nodes();
        const auto found = Inside(nodes, within, tag, false);
        if (ordinal < 0 || size_t(ordinal) >= found.size()) return false;
        const Node& n = nodes[size_t(found[size_t(ordinal)])];
        m_xml.erase(n.begin, n.end - n.begin);
        return true;
    }

private:
    /// One element of the text: its start tag [begin, startEnd], its end tag [closeBegin, end).
    struct Node
    {
        std::string tag;
        size_t begin = 0, startEnd = 0, closeBegin = 0, end = 0;
        bool selfClosing = false;
        int parent = -1;
        int depth = 0;
    };

    /// The elements of the text in document order (comments, declarations and CDATA skipped).
    std::vector<Node> Nodes() const
    {
        std::vector<Node> nodes;
        std::vector<int> open;
        for (size_t at = m_xml.find('<'); at != std::string::npos; at = m_xml.find('<', at + 1))
        {
            if (at + 1 >= m_xml.size()) break;
            const char c = m_xml[at + 1];
            if (c == '?' || c == '!')
            {
                const char* closer = m_xml.compare(at, 4, "<!--") == 0 ? "-->" : m_xml.compare(at, 9, "<![CDATA[") == 0 ? "]]>" : ">";
                const size_t e = m_xml.find(closer, at);
                if (e == std::string::npos) break;
                at = e;
                continue;
            }
            size_t e = at + 1;
            char quote = 0;
            for (; e < m_xml.size(); ++e)
            {
                const char ch = m_xml[e];
                if (quote)
                {
                    if (ch == quote) quote = 0;
                }
                else if (ch == '"' || ch == '\'')
                    quote = ch;
                else if (ch == '>')
                    break;
            }
            if (e >= m_xml.size()) break;
            if (c == '/')
            {
                if (!open.empty())
                {
                    Node& n = nodes[size_t(open.back())];
                    n.closeBegin = at;
                    n.end = e + 1;
                    open.pop_back();
                }
                at = e;
                continue;
            }
            Node n;
            size_t t = at + 1;
            while (t < e && !std::isspace(static_cast<unsigned char>(m_xml[t])) && m_xml[t] != '/') ++t;
            n.tag = m_xml.substr(at + 1, t - at - 1);
            n.begin = at;
            n.startEnd = e;
            size_t back = e;
            while (back > at && std::isspace(static_cast<unsigned char>(m_xml[back - 1]))) --back;
            n.selfClosing = back > at && m_xml[back - 1] == '/';
            n.parent = open.empty() ? -1 : open.back();
            n.depth = int(open.size());
            if (n.selfClosing) n.closeBegin = n.end = e + 1;
            nodes.push_back(n);
            if (!n.selfClosing) open.push_back(int(nodes.size() - 1));
            at = e;
        }
        return nodes;
    }

    /// Indexes of the elements tag (any if empty) inside the first element within (the whole text if empty).
    static std::vector<int> Inside(const std::vector<Node>& nodes, const std::string& within, const std::string& tag, bool direct)
    {
        int root = -1;
        if (!within.empty())
        {
            for (size_t i = 0; i < nodes.size() && root < 0; ++i)
                if (nodes[i].tag == within) root = int(i);
            if (root < 0) return {};
        }
        std::vector<int> out;
        for (size_t i = 0; i < nodes.size(); ++i)
        {
            if (!tag.empty() && nodes[i].tag != tag) continue;
            if (root >= 0)
            {
                if (direct ? nodes[i].parent != root : !(nodes[i].begin > nodes[size_t(root)].begin && nodes[i].end <= nodes[size_t(root)].end)) continue;
            }
            else if (direct && nodes[i].parent != -1)
                continue;
            out.push_back(int(i));
        }
        return out;
    }

    /// The attributes of a start tag, raw (still escaped), in order.
    std::vector<std::pair<std::string, std::string>> Attrs(const Node& n) const
    {
        std::vector<std::pair<std::string, std::string>> out;
        size_t at = n.begin + 1 + n.tag.size();
        while (at < n.startEnd)
        {
            while (at < n.startEnd && (std::isspace(static_cast<unsigned char>(m_xml[at])) || m_xml[at] == '/')) ++at;
            const size_t eq = m_xml.find('=', at);
            if (eq == std::string::npos || eq >= n.startEnd) break;
            std::string name = m_xml.substr(at, eq - at);
            while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
            size_t q = eq + 1;
            while (q < n.startEnd && std::isspace(static_cast<unsigned char>(m_xml[q]))) ++q;
            if (q >= n.startEnd || (m_xml[q] != '"' && m_xml[q] != '\'')) break;
            const size_t close = m_xml.find(m_xml[q], q + 1);
            if (close == std::string::npos || close > n.startEnd) break;
            out.emplace_back(name, m_xml.substr(q + 1, close - q - 1));
            at = close + 1;
        }
        return out;
    }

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
    XmlWrap m_wrap;
    std::string m_head;  ///< Surge: the 32-byte header
    std::string m_trail; ///< bytes after the XML (Surge: its wavetables)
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
        return std::make_unique<XmlDoc>(std::move(xml), XmlWrap::JuceBlock, std::string(), s.substr(8 + n));
    }
    size_t lead = 0;
    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB) lead = 3;
    while (lead < s.size() && std::isspace(static_cast<unsigned char>(s[lead]))) ++lead;
    if (lead < s.size() && s[lead] == '<') return std::make_unique<XmlDoc>(s, XmlWrap::Bare, std::string(), std::string());
    error = "the state is neither a JUCE state block nor XML";
    return nullptr;
}

std::unique_ptr<PatchDoc> DecodeSurge(const std::vector<uint8_t>& state, std::string& error)
{
    if (state.size() < 33 || std::memcmp(state.data(), "sub3", 4) != 0)
    {
        error = "the state is not Surge XT's (no \"sub3\" header)";
        return nullptr;
    }
    const uint32_t n = uint32_t(state[4]) | uint32_t(state[5]) << 8 | uint32_t(state[6]) << 16 | uint32_t(state[7]) << 24;
    if (n == 0 || 32 + size_t(n) > state.size() || state[32] != '<')
    {
        error = "the Surge XT state is damaged (its XML size does not fit)";
        return nullptr;
    }
    const std::string s(state.begin(), state.end());
    return std::make_unique<XmlDoc>(s.substr(32, n), XmlWrap::Surge, s.substr(0, 32), s.substr(32 + n));
}

// -------------------------------------------------------------------------------------- u-he state
// u-he synths (Podolski, TyrellN6, Zebralette 3; Diva, Hive and Zebra the same way) keep a patch as
// the text of their .h2p preset files:
//   #pgm=Name.h2p                    the preset's name
//   /*@Meta ... */                   the preset browser's fields: a line "Author:", then 'the value'
//   #AM=Podolski, #Vers=, #ms=...    header lines (#ms: the modulation sources, in code order)
//   #cm=VCF0, then Cut=150.00 ...    sections of key=value lines
//   // Section for ugly compressed binary Data ...   data the synth reads back as it is
// then NULs. VST3 puts the length of what follows (4 bytes, little-endian) before the text; CLAP
// does not. Paths: "#pgm" (a header line), "@Author" (a field of the meta block), "VCF0/Cut" (a key
// in a section). A change replaces a value where it is; every other byte stays as it was.

bool UheLooks(const std::vector<uint8_t>& s, size_t at)
{
    for (const char* lead : {"#pgm=", "#AM=", "/*@Meta"})
    {
        const size_t n = std::strlen(lead);
        if (s.size() >= at + n && std::memcmp(s.data() + at, lead, n) == 0) return true;
    }
    return false;
}

/// A value of a key=value line: a number when it is only one ("150.00", "-12"), else the text.
json UheValue(const std::string& v)
{
    if (!v.empty() && v.find_first_not_of("+-0123456789.") == std::string::npos)
    {
        char* end = nullptr;
        const double d = std::strtod(v.c_str(), &end);
        if (end == v.c_str() + v.size() && std::isfinite(d))
        {
            if (v.find('.') == std::string::npos && std::fabs(d) < 1e15) return json(static_cast<long long>(d));
            return json(d);
        }
    }
    return json(v);
}

/// A number as the synth writes the value it replaces: as many decimals ("55.10"), or a whole number.
std::string UheNumber(const json& value, const std::string& old)
{
    const size_t dot = old.find('.');
    const int decimals = dot == std::string::npos ? 0 : int(old.size() - dot - 1);
    const double d = value.get<double>();
    if (decimals == 0 && d == std::floor(d) && std::fabs(d) < 1e15) return std::to_string(static_cast<long long>(d));
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", decimals > 0 ? decimals : 2, d);
    return buf;
}

/// A meta value as u-he writes it inside quotes: \r\n for a line break, \' \" and \\.
std::string UheMetaEscape(const std::string& v)
{
    std::string out;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const char c = v[i];
        if (c == '\r' && i + 1 < v.size() && v[i + 1] == '\n') continue;
        if (c == '\n') out += "\\r\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\'' || c == '"' || c == '\\') out += std::string("\\") + c;
        else out += c;
    }
    return out;
}

std::string UheMetaUnescape(const std::string& v)
{
    std::string out;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (v[i] != '\\' || i + 1 >= v.size())
        {
            out += v[i];
            continue;
        }
        const char c = v[++i];
        if (c == 'r') out += '\r';
        else if (c == 'n') out += '\n';
        else if (c == '\'' || c == '"' || c == '\\') out += c;
        else out += std::string("\\") + c;
    }
    std::string lf; // line breaks as \n
    for (size_t i = 0; i < out.size(); ++i)
        if (!(out[i] == '\r' && i + 1 < out.size() && out[i + 1] == '\n')) lf += out[i];
    return lf;
}

bool UheMetaKey(const std::string& key)
{
    return !key.empty() && key.size() <= 64 &&
           std::all_of(key.begin(), key.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

class UheDoc final : public PatchDoc
{
public:
    UheDoc(std::string text, bool lengthHeader, uint32_t lengthExtra, std::string trail)
        : m_text(std::move(text)), m_lengthHeader(lengthHeader), m_lengthExtra(lengthExtra), m_trail(std::move(trail))
    {
        m_container = "u-he";
    }

    const std::string& Text() const { return m_text; }
    void SetText(std::string text) { m_text = std::move(text); }

    bool Get(const std::string& path, json& out) const override
    {
        if (!path.empty() && path[0] == '@')
        {
            // a field the preset does not have is empty: Set adds it
            const std::string key = path.substr(1);
            if (!UheMetaKey(key)) return false;
            size_t b = 0, e = 0;
            out = MetaValue(key, b, e) ? json(UheMetaUnescape(m_text.substr(b, e - b))) : json("");
            return true;
        }
        size_t b = 0, e = 0;
        if (!Locate(path, b, e)) return false;
        out = UheValue(m_text.substr(b, e - b));
        return true;
    }

    bool Set(const std::string& path, const json& value) override
    {
        std::string text;
        if (value.is_string()) text = value.get<std::string>();
        else if (value.is_boolean()) text = value.get<bool>() ? "1" : "0";
        else if (!value.is_number()) return false;
        if (text.find('\0') != std::string::npos) return false;
        if (!path.empty() && path[0] == '@')
        {
            const std::string key = path.substr(1);
            if (!UheMetaKey(key)) return false;
            if (value.is_number()) text = AttrText(value);
            const std::string escaped = UheMetaEscape(text);
            size_t b = 0, e = 0;
            if (MetaValue(key, b, e))
            {
                m_text.replace(b, e - b, escaped);
                return true;
            }
            const std::string entry = key + ":\n'" + escaped + "'\n\n";
            size_t mb = 0, me = 0;
            if (MetaBlock(mb, me))
            {
                m_text.insert(me, entry);
                return true;
            }
            // no meta block yet: one after the #pgm line, where the synth puts it
            size_t at = 0;
            if (m_text.compare(0, 5, "#pgm=") == 0)
            {
                at = m_text.find('\n');
                at = at == std::string::npos ? m_text.size() : at + 1;
            }
            m_text.insert(at, "/*@Meta\n\n" + entry + "*/\n\n");
            return true;
        }
        size_t b = 0, e = 0;
        if (!Locate(path, b, e)) return false;
        if (value.is_number()) text = UheNumber(value, m_text.substr(b, e - b));
        if (text.find_first_of("\r\n") != std::string::npos) return false;
        m_text.replace(b, e - b, text);
        return true;
    }

    std::vector<uint8_t> Encode() const override
    {
        std::string out;
        if (m_lengthHeader)
        {
            const uint32_t len = uint32_t(m_text.size()) + m_lengthExtra;
            for (int i = 0; i < 4; ++i) out += static_cast<char>(len >> (8 * i));
        }
        out += m_text;
        out += m_trail;
        return std::vector<uint8_t>(out.begin(), out.end());
    }

    std::string Dump(const std::string& path, size_t maxChars, size_t) const override
    {
        const size_t body = BodyEnd();
        if (path.empty() || path == "/")
        {
            std::string s = m_text.substr(0, body);
            if (body < m_text.size())
                s += "\n(then " + std::to_string(m_text.size() - body) + " characters of the synth's packed data, kept as they are)";
            return Cut(s, maxChars);
        }
        if (path == "@" || path == "@Meta")
        {
            size_t mb = 0, me = 0;
            return MetaBlock(mb, me) ? Cut(m_text.substr(mb, me + 2 - mb), maxChars) : "(no meta block: @Author and the like are empty)";
        }
        if (path == "#")
        {
            std::string s;
            ForHeaderLines([&](size_t b, size_t e) { s += m_text.substr(b, e - b) + "\n"; });
            return Cut(s, maxChars);
        }
        if (path.find('/') != std::string::npos || path[0] == '#' || path[0] == '@')
        {
            json v;
            return Get(path, v) ? Cut(path + " = " + v.dump(), maxChars) : "(nothing at " + path + ")";
        }
        size_t b = 0, e = 0;
        if (!Section(path, b, e)) return "(no section #cm=" + path + ")";
        return Cut(m_text.substr(b, e - b), maxChars);
    }

    /// The keys of a section that hold numbers.
    std::vector<std::string> NumericKeys(const std::string& path) const override
    {
        std::vector<std::string> out;
        size_t b = 0, e = 0;
        if (!Section(path, b, e)) return out;
        ForLines(LineAfter(b), e, [&](size_t lb, size_t le) {
            const size_t eq = m_text.find('=', lb);
            if (eq < le && m_text[lb] != '#' && UheValue(m_text.substr(eq + 1, le - eq - 1)).is_number()) out.push_back(m_text.substr(lb, eq - lb));
        });
        return out;
    }

    /// The values of a header line that repeats ("#ms": the modulation sources), in order.
    std::vector<std::string> List(const std::string& path) const override
    {
        std::vector<std::string> out;
        if (path.empty() || path[0] != '#') return out;
        const std::string lead = path + "=";
        ForHeaderLines([&](size_t b, size_t e) {
            if (m_text.compare(b, lead.size(), lead) == 0) out.push_back(m_text.substr(b + lead.size(), e - b - lead.size()));
        });
        return out;
    }

private:
    /// Where the line after the one at `at` begins (the end of the text if none).
    size_t LineAfter(size_t at) const
    {
        const size_t nl = m_text.find('\n', at);
        return nl == std::string::npos ? m_text.size() : nl + 1;
    }

    /// Calls fn(begin, end) for each line in [from, to), end before "\r\n" or "\n".
    template <typename Fn>
    void ForLines(size_t from, size_t to, Fn fn) const
    {
        if (from == std::string::npos) return;
        to = std::min(to, m_text.size());
        for (size_t b = from; b < to;)
        {
            size_t e = m_text.find('\n', b);
            const size_t next = e == std::string::npos || e >= to ? to : e + 1;
            if (e == std::string::npos || e > to) e = to;
            if (e > b && m_text[e - 1] == '\r') --e;
            fn(b, e);
            b = next;
        }
    }

    /// The meta block: mb at "/*@Meta", me at its "*/". It comes before the first section.
    bool MetaBlock(size_t& mb, size_t& me) const
    {
        const size_t firstSection = m_text.find("\n#cm=");
        mb = m_text.compare(0, 7, "/*@Meta") == 0 ? 0 : m_text.find("\n/*@Meta");
        if (mb == std::string::npos || mb > firstSection) return false;
        if (m_text[mb] == '\n') ++mb;
        me = m_text.find("*/", mb);
        return me != std::string::npos && me < firstSection;
    }

    /// The quoted value of a meta field: [b, e) between its quotes.
    bool MetaValue(const std::string& key, size_t& b, size_t& e) const
    {
        size_t mb = 0, me = 0;
        if (!MetaBlock(mb, me)) return false;
        bool found = false;
        size_t valueLine = std::string::npos;
        ForLines(mb, me, [&](size_t lb, size_t le) {
            if (found && valueLine == std::string::npos && le > lb) valueLine = lb;
            if (!found && m_text.compare(lb, le - lb, key + ":") == 0) found = true;
        });
        if (valueLine == std::string::npos || m_text[valueLine] != '\'') return false;
        b = valueLine + 1;
        for (e = b; e < me; ++e)
        {
            if (m_text[e] == '\\') ++e;
            else if (m_text[e] == '\'') return true;
        }
        return false;
    }

    /// Where the sections begin: the first line "#cm=" after the meta block.
    size_t FirstSection() const
    {
        size_t mb = 0, me = 0;
        const size_t from = MetaBlock(mb, me) ? me : 0;
        if (from == 0 && m_text.compare(0, 4, "#cm=") == 0) return 0;
        const size_t at = m_text.find("\n#cm=", from);
        return at == std::string::npos ? m_text.size() : at + 1;
    }

    /// Where the text stops being key=value lines: the "// Section for ugly compressed binary
    /// Data" comment (or "$$$$" data) after the sections.
    size_t BodyEnd() const
    {
        size_t end = m_text.size();
        bool done = false;
        ForLines(FirstSection(), m_text.size(), [&](size_t b, size_t) {
            if (!done && (m_text.compare(b, 2, "//") == 0 || m_text.compare(b, 4, "$$$$") == 0))
            {
                end = b;
                done = true;
            }
        });
        return end;
    }

    template <typename Fn>
    void ForHeaderLines(Fn fn) const
    {
        size_t mb = 0, me = 0;
        const bool meta = MetaBlock(mb, me);
        ForLines(0, FirstSection(), [&](size_t b, size_t e) {
            if (!meta || b < mb || b > me + 1) fn(b, e);
        });
    }

    /// A section: [b, e) from its "#cm=" line to the next one (or the end of the sections).
    bool Section(const std::string& name, size_t& b, size_t& e) const
    {
        const size_t body = BodyEnd();
        b = e = std::string::npos;
        ForLines(FirstSection(), body, [&](size_t lb, size_t le) {
            if (m_text.compare(lb, 4, "#cm=") != 0) return;
            if (b != std::string::npos && e == std::string::npos) e = lb;
            else if (b == std::string::npos && m_text.compare(lb + 4, le - lb - 4, name) == 0 && le - lb - 4 == name.size()) b = lb;
        });
        if (b == std::string::npos) return false;
        if (e == std::string::npos) e = body;
        return true;
    }

    /// The value of "#key" (a header line) or "SECTION/key": [b, e) after the '='.
    bool Locate(const std::string& path, size_t& b, size_t& e) const
    {
        b = e = std::string::npos;
        if (path.empty()) return false;
        if (path[0] == '#' && path.find('/') == std::string::npos)
        {
            const std::string lead = path + "=";
            ForHeaderLines([&](size_t lb, size_t le) {
                if (b == std::string::npos && m_text.compare(lb, lead.size(), lead) == 0)
                {
                    b = lb + lead.size();
                    e = le;
                }
            });
            return b != std::string::npos;
        }
        const size_t slash = path.find('/');
        if (slash == std::string::npos || slash == 0 || slash + 1 >= path.size()) return false;
        size_t sb = 0, se = 0;
        if (!Section(path.substr(0, slash), sb, se)) return false;
        const std::string lead = path.substr(slash + 1) + "=";
        ForLines(LineAfter(sb), se, [&](size_t lb, size_t le) {
            if (b == std::string::npos && m_text.compare(lb, lead.size(), lead) == 0)
            {
                b = lb + lead.size();
                e = le;
            }
        });
        return b != std::string::npos;
    }

    std::string m_text;
    bool m_lengthHeader;
    uint32_t m_lengthExtra; ///< bytes after the text that the length header counts (the NULs)
    std::string m_trail;
};

std::unique_ptr<UheDoc> DecodeUheDoc(const std::vector<uint8_t>& state, std::string& error)
{
    size_t start = 0, limit = state.size();
    bool header = false;
    if (state.size() >= 8 && !UheLooks(state, 0))
    {
        const uint32_t n = uint32_t(state[0]) | uint32_t(state[1]) << 8 | uint32_t(state[2]) << 16 | uint32_t(state[3]) << 24;
        if (n >= 4 && 4 + size_t(n) <= state.size() && UheLooks(state, 4))
        {
            header = true;
            start = 4;
            limit = 4 + size_t(n);
        }
    }
    if (!header && !UheLooks(state, 0))
    {
        error = "the state is not a u-he patch (it does not start with #pgm=, #AM= or /*@Meta)";
        return nullptr;
    }
    size_t end = start;
    while (end < limit && state[end] != 0) ++end;
    std::string text(state.begin() + long(start), state.begin() + long(end));
    if (text.find("#AM=") == std::string::npos || text.find("\n#cm=") == std::string::npos)
    {
        error = "the u-he state has no #AM= line or no sections (#cm=)";
        return nullptr;
    }
    return std::make_unique<UheDoc>(std::move(text), header, uint32_t(limit - end), std::string(state.begin() + long(end), state.end()));
}

std::unique_ptr<PatchDoc> DecodeUhe(const std::vector<uint8_t>& state, std::string& error) { return DecodeUheDoc(state, error); }

// ------------------------------------------------------------------------------------ vocabularies

/// A field's allowed values: raw value -> the name shown, in order.
struct Vocabulary
{
    std::vector<std::pair<json, std::string>> entries;
    bool any = false; ///< no vocabulary: any value
};

bool SameValue(const json& a, const json& b);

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
        // the values of a list in the state, by their place in it (u-he's #ms: modulation sources)
        if (spec.contains("list_of"))
        {
            long long code = 0;
            for (const auto& name : doc.List(spec["list_of"].get<std::string>())) v.entries.emplace_back(json(code++), name);
        }
        if (spec.contains("keys_of"))
        {
            for (const auto& x : spec.value("extra", json::array())) v.entries.emplace_back(x, x.get<std::string>());
            for (const auto& k : doc.NumericKeys(spec["keys_of"].get<std::string>())) v.entries.emplace_back(json(k), k);
        }
        // the tags of the children of an element, those whose attributes match "where" (XML states)
        if (spec.contains("elements_in"))
        {
            const json& where = Child(spec, "where");
            for (const auto& el : doc.Elements("", spec["elements_in"].get<std::string>(), true))
            {
                bool ok = true;
                for (auto w = where.begin(); w != where.end() && ok; ++w)
                    ok = el.attrs.contains(w.key()) && SameValue(w.value(), el.attrs[w.key()]);
                if (ok) v.entries.emplace_back(json(el.tag), el.tag);
            }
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

// A collection of kind "elements" holds elements that come and go (Surge XT's <modrouting>): no
// slots, an item is the k-th element. A field is an attribute ("attr") or the tag of the element
// it is in ("parent": true); "default" is its value when the attribute is not written.

bool IsElements(const json& coll) { return coll.value("kind", "") == "elements"; }

std::vector<PatchDoc::StateElement> ItemsOf(const PatchDoc& doc, const json& coll)
{
    return doc.Elements(coll.value("element", ""), coll.value("within", ""), false);
}

/// The raw value of a field of an element item, or null.
json ElementField(const json& field, const PatchDoc::StateElement& el)
{
    if (field.value("parent", false)) return el.parent;
    const std::string attr = field.value("attr", "");
    if (el.attrs.contains(attr)) return el.attrs[attr];
    return field.contains("default") ? field["default"] : json();
}

/// The raw values of all fields of an element item.
json ElementRaw(const json& coll, const PatchDoc::StateElement& el)
{
    json raw = json::object();
    const json& fields = Child(coll, "fields");
    for (auto it = fields.begin(); it != fields.end(); ++it)
    {
        json v = ElementField(it.value(), el);
        if (!v.is_null()) raw[it.key()] = v;
    }
    return raw;
}

/// Whether two raw items are the same item by the collection's key fields.
bool SameKey(const json& coll, const json& a, const json& b)
{
    for (const auto& k : coll.value("key", json::array()))
    {
        const std::string name = k.get<std::string>();
        const json x = a.value(name, json()), y = b.value(name, json());
        if (x.is_null() != y.is_null() || (!x.is_null() && !SameValue(x, y))) return false;
    }
    return true;
}

} // namespace

std::unique_ptr<PatchDoc> DecodePatch(const std::string& container, const std::vector<uint8_t>& state, std::string& error)
{
    if (container == "json") return DecodeJson(state, error);
    if (container == "juce-xml") return DecodeJuceXml(state, error);
    if (container == "surge") return DecodeSurge(state, error);
    if (container == "u-he") return DecodeUhe(state, error);
    if (container.empty())
    {
        std::string ignored;
        if (auto d = DecodeJson(state, ignored)) return d;
        if (auto d = DecodeJuceXml(state, ignored)) return d;
        if (auto d = DecodeSurge(state, ignored)) return d;
        if (auto d = DecodeUhe(state, ignored)) return d;
        error = "Chameleon has no decoder for this state (neither JSON, JUCE XML, Surge XT's XML nor a u-he patch)";
        return nullptr;
    }
    error = "unknown container \"" + container + "\"";
    return nullptr;
}

bool UheStateText(const std::vector<uint8_t>& state, std::string& text)
{
    std::string error;
    auto doc = DecodeUheDoc(state, error);
    if (!doc) return false;
    text = doc->Text();
    return true;
}

bool UheStateLike(const std::vector<uint8_t>& like, const std::string& text, std::vector<uint8_t>& out)
{
    std::string error;
    auto doc = DecodeUheDoc(like, error);
    if (!doc) return false;
    doc->SetText(text.substr(0, std::strlen(text.c_str())));
    out = doc->Encode();
    return true;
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

namespace
{

struct ServerProfiles
{
    std::mutex mutex;
    std::vector<SynthProfile> profiles;
    std::chrono::steady_clock::time_point fetched{};
    bool any = false;
};

ServerProfiles& Server()
{
    static ServerProfiles s;
    return s;
}

} // namespace

bool VersionAtLeast(const std::string& version, const std::string& least)
{
    auto parts = [](const std::string& v, long out[3]) {
        const char* s = v.c_str();
        for (int i = 0; i < 3; ++i)
        {
            char* end = nullptr;
            out[i] = std::strtol(s, &end, 10);
            s = *end == '.' ? end + 1 : end;
        }
    };
    long a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    parts(version, a);
    parts(least, b);
    for (int i = 0; i < 3; ++i)
        if (a[i] != b[i]) return a[i] > b[i];
    return true;
}

size_t RememberServerProfiles(const json& response, const std::string& version, bool fresh, std::vector<std::string>* problems)
{
    std::vector<SynthProfile> took;
    const json& list = Child(response, "profiles").is_array() ? response["profiles"] : json::array();
    for (const auto& j : list)
    {
        const std::string id = j.is_object() ? j.value("id", std::string("?")) : std::string("?");
        auto skip = [&](const std::string& why) {
            if (problems) problems->push_back("sample.cloud's profile " + id + ": " + why);
        };
        if (j.dump().size() > 256 * 1024)
        {
            skip("over 256 KB");
            continue;
        }
        SynthProfile p;
        std::string error;
        if (!ParseProfile(j.dump(), p, error))
        {
            skip(error);
            continue;
        }
        const std::string container = p.j.value("container", "");
        if (container != "json" && container != "juce-xml" && container != "surge" && container != "u-he")
        {
            skip("its container " + container + " needs a newer Chameleon");
            continue;
        }
        const std::string requires_ = Child(p.j, "requires").value("chameleon", std::string());
        if (!requires_.empty() && !VersionAtLeast(version, requires_))
        {
            skip("it needs Chameleon " + requires_);
            continue;
        }
        p.source = "sample.cloud";
        took.push_back(std::move(p));
    }
    ServerProfiles& s = Server();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!fresh && s.any) return took.size(); // the cache never replaces what came from the server
    s.profiles = std::move(took);
    s.any = true;
    if (fresh) s.fetched = std::chrono::steady_clock::now();
    return s.profiles.size();
}

double ServerProfilesAge()
{
    ServerProfiles& s = Server();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.fetched.time_since_epoch().count() == 0) return -1.0;
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - s.fetched).count();
}

std::vector<SynthProfile> LoadProfiles(const std::string& overrideDir, std::vector<std::string>* problems)
{
    std::vector<SynthProfile> out;
    for (const EmbeddedFile& f : {embedded::ProfileVital(), embedded::ProfileOdin2(), embedded::ProfileSurgeXt(), embedded::ProfileVaporizer2(),
                                  embedded::ProfilePodolski(), embedded::ProfileTyrellN6(), embedded::ProfileZebralette3(), embedded::ProfileBazilleCM()})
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
    {
        ServerProfiles& s = Server();
        std::lock_guard<std::mutex> lock(s.mutex);
        for (const SynthProfile& p : s.profiles)
        {
            auto same = std::find_if(out.begin(), out.end(), [&](const SynthProfile& x) { return x.id == p.id; });
            if (same != out.end()) *same = p;
            else out.push_back(p);
        }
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
    if (coll && IsElements(*coll))
    {
        const auto items = ItemsOf(doc, *coll);
        if (index < 0 || size_t(index) >= items.size()) return nullptr;
        json item = {{"index", index}};
        const json raw = ElementRaw(*coll, items[size_t(index)]);
        const json& fields = Child(*coll, "fields");
        for (auto it = fields.begin(); it != fields.end(); ++it)
            if (raw.contains(it.key())) item[it.key()] = Display(VocabularyOf(p, doc, it.value()), raw[it.key()]);
        return item;
    }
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
        json fieldNames = json::array();
        for (auto f = c["fields"].begin(); f != c["fields"].end(); ++f)
        {
            json fd = {{"name", f.key()}};
            if (f.value().contains("values")) fd["vocabulary"] = f.value()["values"];
            for (const char* k : {"type", "min", "max", "default", "required"})
                if (f.value().contains(k)) fd[k] = f.value()[k];
            fieldNames.push_back(fd);
        }
        if (IsElements(c))
        {
            json items = json::array();
            const size_t n = ItemsOf(doc, c).size();
            for (size_t i = 0; i < n; ++i) items.push_back(ReadItem(p, doc, it.key(), int(i)));
            colls[it.key()] = {{"title", c.value("title", it.key())}, {"description", c.value("description", "")}, {"count", n},
                               {"fields", fieldNames}, {"items", items}};
            continue;
        }
        json used = json::array();
        int free = 0;
        for (int i = 0; i < c.value("count", 0); ++i)
        {
            const bool isFree = IsFree(p, doc, c, i);
            free += isFree ? 1 : 0;
            if (!isFree || o.emptyItems) used.push_back(ReadItem(p, doc, it.key(), i));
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

namespace
{

/// The edit's "set" as raw values, checked against the fields and vocabularies.
bool RawSet(const SynthProfile& p, const PatchDoc& doc, const json& coll, const ItemEdit& e, json& out, std::string& error)
{
    out = json::object();
    const json& fields = Child(coll, "fields");
    if (!e.set.is_object()) return true;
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
        out[it.key()] = raw;
    }
    return true;
}

/// Adds an element item with raw field values; index: where it is now.
bool AddItem(const json& coll, PatchDoc& doc, const ItemEdit& e, const json& raw, int& index, std::string& error)
{
    const json& fields = Child(coll, "fields");
    std::string parent;
    std::vector<std::pair<std::string, json>> attrs;
    for (auto it = fields.begin(); it != fields.end(); ++it)
    {
        const json& f = it.value();
        const bool has = raw.contains(it.key());
        if (!has && f.value("required", false))
        {
            error = "a new " + e.collection + " item needs " + it.key();
            return false;
        }
        if (f.value("parent", false))
        {
            if (has) parent = raw[it.key()].get<std::string>();
            continue;
        }
        if (has) attrs.emplace_back(f.value("attr", it.key()), raw[it.key()]);
        else if (f.contains("default") && f.value("write_default", false)) attrs.emplace_back(f.value("attr", it.key()), f["default"]);
    }
    // in the order the profile lists the attributes, as the synth writes them
    const json order = coll.value("attributes", json::array());
    std::stable_sort(attrs.begin(), attrs.end(), [&](const auto& a, const auto& b) {
        auto pos = [&](const std::string& n) {
            for (size_t i = 0; i < order.size(); ++i)
                if (order[i] == n) return i;
            return order.size();
        };
        return pos(a.first) < pos(b.first);
    });
    if (!doc.AddElement(coll.value("within", ""), parent, coll.value("element", ""), attrs))
    {
        error = "the state has no " + parent + " to add it to";
        return false;
    }
    const auto items = ItemsOf(doc, coll);
    json full = raw;
    for (auto it = fields.begin(); it != fields.end(); ++it)
        if (!full.contains(it.key()) && it.value().contains("default")) full[it.key()] = it.value()["default"];
    index = -1;
    for (size_t i = 0; i < items.size() && index < 0; ++i)
        if (SameKey(coll, ElementRaw(coll, items[i]), full)) index = int(i);
    return true;
}

bool EditElements(const SynthProfile& p, PatchDoc& doc, const json& coll, const ItemEdit& e, int& index, std::string& error)
{
    const auto items = ItemsOf(doc, coll);
    const std::string within = coll.value("within", ""), element = coll.value("element", "");
    if (e.index >= 0 && size_t(e.index) >= items.size())
    {
        error = items.empty() ? "the " + e.collection + " collection is empty: leave index out to add an item"
                              : "index goes from 0 to " + std::to_string(items.size() - 1) + "; leave it out to add an item";
        return false;
    }
    json raw;
    if (!RawSet(p, doc, coll, e, raw, error)) return false;
    const json& fields = Child(coll, "fields");
    if (e.index < 0)
    {
        if (raw.empty())
        {
            error = "nothing to add: give \"set\"";
            return false;
        }
        // the same key (destination, source...) is there: change that item
        json full = raw;
        for (auto it = fields.begin(); it != fields.end(); ++it)
            if (!full.contains(it.key()) && it.value().contains("default")) full[it.key()] = it.value()["default"];
        for (size_t i = 0; i < items.size(); ++i)
            if (SameKey(coll, ElementRaw(coll, items[i]), full))
            {
                ItemEdit again = e;
                again.index = int(i);
                return EditElements(p, doc, coll, again, index, error);
            }
        return AddItem(coll, doc, e, raw, index, error);
    }
    index = e.index;
    const json now = ElementRaw(coll, items[size_t(index)]);
    if (e.clear && raw.empty())
    {
        if (doc.RemoveElement(within, element, index)) return true;
        error = "could not remove item " + std::to_string(index);
        return false;
    }
    bool moves = e.clear;
    for (auto it = raw.begin(); it != raw.end(); ++it)
        if (fields[it.key()].value("parent", false) && !SameValue(it.value(), now.value(it.key(), json()))) moves = true;
    if (moves)
    {
        // another parent (or cleared first): take it out and add it where it belongs now
        json merged = e.clear ? json::object() : now;
        for (auto it = raw.begin(); it != raw.end(); ++it) merged[it.key()] = it.value();
        if (!doc.RemoveElement(within, element, index))
        {
            error = "could not remove item " + std::to_string(index);
            return false;
        }
        return AddItem(coll, doc, e, merged, index, error);
    }
    for (auto it = raw.begin(); it != raw.end(); ++it)
        if (!doc.SetElementAttr(within, element, index, fields[it.key()].value("attr", it.key()), it.value()))
        {
            error = "could not set " + it.key() + " of item " + std::to_string(index);
            return false;
        }
    return true;
}

} // namespace

bool EditCollection(const SynthProfile& p, PatchDoc& doc, const ItemEdit& e, int& index, std::string& error)
{
    const json* coll = Collection(p, e.collection, error);
    if (!coll) return false;
    if (IsElements(*coll)) return EditElements(p, doc, *coll, e, index, error);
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
    if (IsElements(*coll))
    {
        const auto items = ItemsOf(doc, *coll);
        if (index < 0 || size_t(index) >= items.size()) return false;
        const json now = ElementRaw(*coll, items[size_t(index)]);
        for (auto it = e.set.begin(); it != e.set.end(); ++it)
        {
            json want;
            std::string ignored;
            if (!fields.contains(it.key()) || !ToRaw(VocabularyOf(p, doc, fields[it.key()]), fields[it.key()], it.value(), want, ignored)) return false;
            if (!now.contains(it.key()) || !SameValue(now[it.key()], want)) return false;
        }
        return true;
    }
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

bool IsElementCollection(const SynthProfile& p, const std::string& collection)
{
    std::string error;
    const json* coll = Collection(p, collection, error);
    return coll && IsElements(*coll);
}

bool ItemPresent(const SynthProfile& p, const PatchDoc& doc, const std::string& collection, const json& item)
{
    std::string error;
    const json* coll = Collection(p, collection, error);
    if (!coll || !item.is_object()) return false;
    const json keys = coll->value("key", json::array());
    for (int i = 0;; ++i)
    {
        const json other = ReadItem(p, doc, collection, i);
        if (other.is_null()) return false;
        bool same = true;
        for (const auto& k : keys)
        {
            const std::string name = k.get<std::string>();
            const json a = item.value(name, json()), b = other.value(name, json());
            if (a.is_null() != b.is_null() || (!a.is_null() && !SameValue(a, b))) same = false;
        }
        if (same) return true;
    }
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

// ------------------------------------------------------------------------------------- type check

namespace
{
const char* TypeWord(const json& v)
{
    if (v.is_null()) return "null";
    if (v.is_boolean()) return "true or false";
    if (v.is_number()) return "a number";
    if (v.is_string()) return "text";
    return v.is_array() ? "a list" : "an object";
}

std::string PointerKey(const std::string& key)
{
    std::string out;
    for (const char c : key)
        if (c == '~') out += "~0";
        else if (c == '/') out += "~1";
        else out += c;
    return out;
}

/// The first value of next whose type is not the one at the same place of now. List items have no
/// fixed place or kind, so they are held against the first item, and only for nulls.
std::string TypeProblem(const json& now, const json& next, const std::string& path, bool nullsOnly)
{
    if (now.is_null()) return {}; // nothing to go by
    const bool same = std::string(TypeWord(now)) == TypeWord(next) || (now.is_boolean() && next.is_number()) || (now.is_number() && next.is_boolean());
    if (!same && (!nullsOnly || next.is_null()))
        return "invalid value at " + (path.empty() ? std::string("/") : path) + ": expected " + TypeWord(now) + ", got " + TypeWord(next);
    if (!same) return {};
    if (next.is_object())
    {
        for (auto it = next.begin(); it != next.end(); ++it)
            if (const auto was = now.find(it.key()); was != now.end())
                if (std::string e = TypeProblem(*was, it.value(), path + "/" + PointerKey(it.key()), nullsOnly); !e.empty()) return e;
    }
    else if (next.is_array() && !now.empty())
        for (size_t i = 0; i < next.size(); ++i)
            if (std::string e = TypeProblem(now[0], next[i], path + "/" + std::to_string(i), true); !e.empty()) return e;
    return {};
}

json ParseState(const std::vector<uint8_t>& state)
{
    size_t n = state.size();
    while (n > 0 && state[n - 1] == 0) --n; // Vital ends its text with a NUL
    if (n == 0 || state[0] != '{') return json(json::value_t::discarded);
    return json::parse(state.begin(), state.begin() + std::ptrdiff_t(n), nullptr, false);
}
} // namespace

std::string CheckStateTypes(const std::vector<uint8_t>& now, const std::vector<uint8_t>& next)
{
    const json was = ParseState(now);
    if (was.is_discarded()) return {};
    const json is = ParseState(next);
    if (is.is_discarded()) return "the state is not valid JSON";
    return TypeProblem(was, is, {}, false);
}

} // namespace scc
