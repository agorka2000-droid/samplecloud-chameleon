#include "chameleon_state.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>

namespace scc
{

namespace
{
constexpr uint32_t kVersion = 1;
constexpr size_t kMaxJson = 1u << 20;

void PutU32(std::vector<uint8_t>& out, uint32_t v)
{
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i)));
}

bool GetU32(const std::vector<uint8_t>& in, size_t& pos, uint32_t& v)
{
    if (pos + 4 > in.size()) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(in[pos + size_t(i)]) << (8 * i);
    pos += 4;
    return true;
}

std::string Str(const nlohmann::json& j, const char* k)
{
    const auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

bool Flag(const nlohmann::json& j, const char* k)
{
    const auto it = j.find(k);
    return it != j.end() && it->is_boolean() && it->get<bool>();
}

std::vector<std::string> Strs(const nlohmann::json& j, const char* k)
{
    std::vector<std::string> out;
    if (const auto it = j.find(k); it != j.end() && it->is_array())
        for (const auto& x : *it)
            if (x.is_string()) out.push_back(x.get<std::string>());
    return out;
}
} // namespace

PatternPlay PatternSettings::For(const Pattern& p) const
{
    PatternPlay play;
    if (p.role != "drums") play.transpose = (tonic < 0 ? 0 : KeyShift(p.tonic < 0 ? 0 : p.tonic, tonic)) + octave * 12;
    if (p.rolled) play.roll = roll;
    return play;
}

namespace
{
nlohmann::json ToJson(const PatternState& s)
{
    const PatternSettings& p = s.settings;
    const PatternFilters& f = s.filters;
    nlohmann::json j = {{"follow_daw", p.followDaw}, {"bpm", p.bpm}, {"tonic", p.tonic}, {"octave", p.octave}, {"roll", p.roll},
                        {"filters", {{"query", f.query}, {"role", f.role}, {"genre", f.genre}, {"scale", f.scale}, {"voices", f.voices}, {"timing", f.timing},
                                     {"controllers", f.controllers}, {"bars", f.bars}, {"rolled", f.rolled}, {"mine", f.mine}}}};
    if (s.pattern) j["pattern"] = PatternToJson(*s.pattern);
    return j;
}

PatternState PatternFrom(const nlohmann::json& j)
{
    const auto num = [](const nlohmann::json& o, const char* k, double fallback, double lo, double hi) {
        const auto it = o.find(k);
        return it != o.end() && it->is_number() ? std::clamp(it->get<double>(), lo, hi) : fallback;
    };
    PatternState s;
    PatternSettings& p = s.settings;
    p.followDaw = j.contains("follow_daw") ? Flag(j, "follow_daw") : true;
    p.bpm = num(j, "bpm", 0.0, 0.0, 300.0);
    if (p.bpm > 0.0 && p.bpm < 20.0) p.bpm = 20.0;
    p.tonic = int(num(j, "tonic", -1, -1, 11));
    p.octave = int(num(j, "octave", 0, -3, 3));
    p.roll = num(j, "roll", 1.0, 0.0, kMaxRoll);
    if (const auto it = j.find("filters"); it != j.end() && it->is_object())
    {
        PatternFilters& f = s.filters;
        f.query = Str(*it, "query");
        f.role = Str(*it, "role");
        f.genre = Str(*it, "genre");
        f.scale = Str(*it, "scale");
        f.voices = Str(*it, "voices");
        f.timing = Str(*it, "timing");
        f.controllers = Strs(*it, "controllers");
        f.bars = int(num(*it, "bars", 0, 0, 16));
        f.rolled = Flag(*it, "rolled");
        f.mine = Flag(*it, "mine");
    }
    if (const auto it = j.find("pattern"); it != j.end())
        if (auto one = ParsePattern(*it)) s.pattern = std::make_shared<const Pattern>(std::move(*one));
    return s;
}
} // namespace

std::vector<uint8_t> SerializeChameleonState(const ChameleonState& s)
{
    nlohmann::json j = nlohmann::json::object();
    if (s.hasPlugin)
        j["plugin"] = {{"format", host::FormatName(s.plugin.format)},
                       {"id", s.plugin.id},
                       {"name", s.plugin.name},
                       {"vendor", s.plugin.vendor},
                       {"version", s.plugin.version},
                       {"path", s.plugin.path}};
    if (!s.preset.Empty())
    {
        j["preset"] = {{"asset_id", s.preset.assetId}, {"title", s.preset.title}, {"product", s.preset.product}, {"path", s.preset.path}};
        if (s.preset.revision > 0) j["preset"]["revision"] = s.preset.revision;
    }
    if (!s.applyPresetFile.empty()) j["apply_preset_file"] = s.applyPresetFile;
    if (!s.params.empty())
    {
        // trailing free slots left out
        size_t n = s.params.size();
        while (n > 0 && s.params[n - 1] < 0) --n;
        j["params"] = std::vector<int64_t>(s.params.begin(), s.params.begin() + std::ptrdiff_t(n));
    }
    if (!s.upload.Empty())
        j["upload_draft"] = {{"opened_for", s.upload.openedFor}, {"title", s.upload.title},     {"description", s.upload.description},
                              {"tags", s.upload.tags},           {"category", s.upload.category}, {"license", s.upload.license},
                              {"author", s.upload.author},       {"public", s.upload.makePublic},  {"update_id", s.upload.updateId},
                              {"sequence", s.upload.sequence}};
    if (const BrowserFilters& b = s.browser; b != BrowserFilters{})
        j["browser"] = {{"query", b.query}, {"category", b.category}, {"author", b.author}, {"product", b.product}, {"tags", b.tags},
                        {"not_tags", b.notTags}, {"hearted", b.hearted}, {"sort", b.sort}, {"descending", b.descending}};
    if (s.pattern.pattern || s.pattern.settings != PatternSettings{} || s.pattern.filters != PatternFilters{}) j["pattern"] = ToJson(s.pattern);
    const std::string text = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

    std::vector<uint8_t> out = {'S', 'C', 'C', 'H'};
    PutU32(out, kVersion);
    PutU32(out, uint32_t(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    PutU32(out, uint32_t(s.blob.size()));
    out.insert(out.end(), s.blob.begin(), s.blob.end());
    return out;
}

bool ParseChameleonState(const std::vector<uint8_t>& in, ChameleonState& out)
{
    out = {};
    if (in.size() < 16 || std::memcmp(in.data(), "SCCH", 4) != 0) return false;
    size_t pos = 4;
    uint32_t version = 0, jsonSize = 0, blobSize = 0;
    if (!GetU32(in, pos, version) || version < 1 || !GetU32(in, pos, jsonSize) || jsonSize > kMaxJson || pos + jsonSize > in.size()) return false;
    const std::string text(reinterpret_cast<const char*>(in.data() + pos), jsonSize);
    pos += jsonSize;
    if (!GetU32(in, pos, blobSize) || pos + blobSize > in.size()) return false;
    out.blob.assign(in.begin() + std::ptrdiff_t(pos), in.begin() + std::ptrdiff_t(pos + blobSize));

    const auto j = nlohmann::json::parse(text, nullptr, false);
    if (!j.is_object()) return false;
    if (const auto p = j.find("plugin"); p != j.end() && p->is_object())
    {
        out.hasPlugin = host::ParseFormat(Str(*p, "format"), out.plugin.format) && !Str(*p, "id").empty();
        out.plugin.id = Str(*p, "id");
        out.plugin.name = Str(*p, "name");
        out.plugin.vendor = Str(*p, "vendor");
        out.plugin.version = Str(*p, "version");
        out.plugin.path = Str(*p, "path");
    }
    if (const auto p = j.find("preset"); p != j.end() && p->is_object())
    {
        out.preset.assetId = Str(*p, "asset_id");
        out.preset.title = Str(*p, "title");
        out.preset.product = Str(*p, "product");
        out.preset.path = Str(*p, "path");
        const auto rev = p->find("revision");
        if (rev != p->end() && rev->is_number_integer()) out.preset.revision = rev->get<int>();
    }
    out.applyPresetFile = Str(j, "apply_preset_file");
    if (const auto p = j.find("params"); p != j.end() && p->is_array())
    {
        for (const auto& v : *p) out.params.push_back(v.is_number_integer() ? v.get<int64_t>() : -1);
        if (out.params.empty()) out.params.push_back(-1); // saved with no slot mapped: not the default mapping
    }
    if (const auto p = j.find("upload_draft"); p != j.end() && p->is_object())
    {
        out.upload.openedFor = Str(*p, "opened_for");
        out.upload.title = Str(*p, "title");
        out.upload.description = Str(*p, "description");
        out.upload.tags = Str(*p, "tags");
        out.upload.category = Str(*p, "category");
        out.upload.license = Str(*p, "license");
        out.upload.author = Str(*p, "author");
        out.upload.updateId = Str(*p, "update_id");
        out.upload.sequence = Str(*p, "sequence");
        out.upload.makePublic = Flag(*p, "public");
    }
    if (const auto p = j.find("browser"); p != j.end() && p->is_object())
    {
        out.browser.query = Str(*p, "query");
        out.browser.category = Str(*p, "category");
        out.browser.author = Str(*p, "author");
        out.browser.product = Str(*p, "product");
        out.browser.tags = Strs(*p, "tags");
        out.browser.notTags = Strs(*p, "not_tags");
        out.browser.hearted = Flag(*p, "hearted");
        out.browser.sort = Str(*p, "sort");
        out.browser.descending = Flag(*p, "descending");
    }
    if (const auto p = j.find("pattern"); p != j.end() && p->is_object()) out.pattern = PatternFrom(*p);
    return true;
}

} // namespace scc
