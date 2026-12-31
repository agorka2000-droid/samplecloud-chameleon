// What a preset upload sends: the upload form's config, the renders the server asks for, the body of
// POST /v1/me/presets/uploads and which bytes go to each file it answers with. No network here, so
// upload-test checks it all.

#include "cloud_session.h"
#include "host/preview_render.h"

#include <algorithm>

namespace scc
{

namespace
{
std::string JsonString(const nlohmann::json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

double JsonNumber(const nlohmann::json& j, const char* key, double fallback)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}

int JsonInt(const nlohmann::json& j, const char* key, int fallback)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_number_integer() ? it->get<int>() : fallback;
}

/// The notes of a sequence: MIDI numbers, seconds and velocities. Empty when any of them is wrong.
std::vector<host::Note> SequenceNotes(const nlohmann::json& x)
{
    constexpr size_t kMaxNotes = 512;
    constexpr double kMaxEnd = 60.0;
    const auto it = x.find("notes");
    if (it == x.end() || !it->is_array() || it->size() > kMaxNotes) return {};
    std::vector<host::Note> out;
    for (const auto& n : *it)
    {
        if (!n.is_object()) return {};
        host::Note note;
        note.start = JsonNumber(n, "start", -1.0);
        note.length = JsonNumber(n, "length", 0.0);
        note.note = JsonInt(n, "note", -1);
        note.velocity = JsonInt(n, "velocity", 0);
        if (!(note.start >= 0.0) || !(note.length > 0.0) || !(note.start + note.length <= kMaxEnd) || note.note < 0 || note.note > 127 ||
            note.velocity < 1 || note.velocity > 127)
            return {};
        out.push_back(note);
    }
    return out;
}

std::string Sha256(const std::vector<uint8_t>& bytes) { return samplecloud::Sha256::Hex(bytes.data(), bytes.size()); }

double SecondsOf(const std::vector<host::Note>& notes)
{
    double end = 0.0;
    for (const auto& n : notes) end = std::max(end, n.start + n.length);
    return end;
}

std::string Trimmed(const std::string& s)
{
    const size_t a = s.find_first_not_of(' ');
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(' ') - a + 1);
}

std::string LowerAscii(std::string s)
{
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}
} // namespace

int CategoryFromHints(const UploadConfig& config, const std::vector<std::string>& hints)
{
    auto same = [](const std::string& x, const std::string& y) {
        return x == y || x + "s" == y || y + "s" == x || x + "es" == y || y + "es" == x;
    };
    for (const std::string& hint : hints)
    {
        const std::string h = LowerAscii(Trimmed(hint));
        if (h.empty()) continue;
        for (size_t i = 0; i < config.categories.size(); ++i)
            if (same(LowerAscii(Trimmed(config.categories[i].name)), h)) return int(i);
    }
    return -1;
}

std::vector<std::string> CleanTags(const std::vector<std::string>& tags, int64_t maxTags)
{
    std::vector<std::string> out;
    for (const std::string& tag : tags)
    {
        const std::string t = LowerAscii(Trimmed(tag));
        if (!t.empty() && t.size() <= 40 && int64_t(out.size()) < maxTags && std::find(out.begin(), out.end(), t) == out.end())
            out.push_back(t);
    }
    return out;
}

UploadConfig ParseUploadConfig(const nlohmann::json& j)
{
    UploadConfig c;
    c.authorName = JsonString(j, "author_name");
    c.accountName = JsonString(j, "account_name");
    c.emailVerified = j.value("email_verified", false);
    if (const auto u = j.find("updates"); u != j.end() && u->is_boolean()) c.updates = u->get<bool>();
    c.profileUrl = JsonString(j, "profile_url");
    c.accountUrl = JsonString(j, "account_url");
    if (const auto it = j.find("categories"); it != j.end() && it->is_array())
        for (const auto& x : *it)
            if (x.is_object() && !JsonString(x, "name").empty())
                c.categories.push_back({JsonString(x, "name"), JsonString(x, "phrase"), JsonInt(x, "root", 48)});
    if (const auto it = j.find("licenses"); it != j.end() && it->is_array())
        for (const auto& x : *it)
            if (x.is_object() && !JsonString(x, "slug").empty())
                c.licenses.push_back({JsonString(x, "slug"), JsonString(x, "title"), JsonString(x, "summary"), JsonString(x, "url")});
    if (const auto it = j.find("limits"); it != j.end() && it->is_object())
    {
        const auto& l = *it;
        c.quotaBytes = l.value("quota_bytes", int64_t(0));
        c.usedBytes = l.value("used_bytes", int64_t(0));
        c.uploadsPerDay = l.value("uploads_per_day", int64_t(0));
        c.uploadsToday = l.value("uploads_today", int64_t(0));
        c.titleChars = l.value("title_chars", int64_t(100));
        c.descriptionChars = l.value("description_chars", int64_t(2000));
        c.maxTags = l.value("tags", int64_t(10));
        c.previewBytes = l.value("preview_bytes", int64_t(0));
        c.previewSeconds = JsonNumber(l, "preview_seconds", c.previewSeconds);
    }
    if (const auto it = j.find("renders"); it != j.end() && it->is_array())
    {
        c.rendersGiven = true;
        for (const auto& x : *it)
            if (x.is_object() && !JsonString(x, "name").empty())
                c.renders.push_back({JsonString(x, "name"), JsonString(x, "phrase"), JsonInt(x, "root", 48)});
        // renders at a tempo of their own: apart from the others, as a Chameleon that did not know
        // the tempo would have played them at 120
        if (const auto t = j.find("tempo_renders"); t != j.end() && t->is_array())
            for (const auto& x : *t)
            {
                if (!x.is_object() || JsonString(x, "name").empty()) continue;
                UploadRender r{JsonString(x, "name"), JsonString(x, "phrase"), JsonInt(x, "root", 48)};
                r.tempo = JsonNumber(x, "tempo", 0.0);
                if (r.tempo >= 20.0 && r.tempo <= 400.0) c.renders.push_back(std::move(r));
            }
    }
    c.phrases = ParsePhraseBook(j);
    c.sequencesUrl = JsonString(j, "sequences_url");
    if (const auto it = j.find("sequences"); it != j.end() && it->is_array())
    {
        auto all = std::make_shared<std::vector<UploadSequence>>();
        for (const auto& x : *it)
        {
            if (!x.is_object()) continue;
            UploadSequence s{JsonString(x, "id"), JsonString(x, "name"), JsonString(x, "category"), JsonNumber(x, "bpm", 120.0)};
            s.notes = SequenceNotes(x);
            s.seconds = SecondsOf(s.notes);
            if (!s.id.empty() && !s.name.empty() && !s.notes.empty() && s.tempo >= 20.0 && s.tempo <= 400.0) all->push_back(std::move(s));
        }
        c.sequences = std::move(all);
    }
    return c;
}

bool UploadConfig::Fits(const UploadSequence& s) const { return s.seconds + 1.0 <= previewSeconds; }

const UploadSequence* UploadConfig::Sequence(const std::string& id) const
{
    if (id.empty()) return nullptr;
    for (const auto& s : *sequences)
        if (s.id == id) return Fits(s) ? &s : nullptr;
    return nullptr;
}

std::map<std::string, MyPreset> ParseMyPresets(const nlohmann::json& j)
{
    std::map<std::string, MyPreset> out;
    const auto data = j.find("data");
    if (data == j.end() || !data->is_array()) return out;
    for (const auto& x : *data)
    {
        if (!x.is_object()) continue;
        MyPreset p;
        p.id = JsonString(x, "id");
        if (p.id.empty()) continue;
        p.title = JsonString(x, "title");
        p.description = JsonString(x, "description");
        p.category = JsonString(x, "category");
        p.license = JsonString(x, "license");
        p.status = JsonString(x, "status");
        p.presetFormat = JsonString(x, "preset_format");
        p.revision = JsonInt(x, "revision", 0);
        p.previewSequence = JsonString(x, "preview_sequence");
        if (const auto pl = x.find("plugin"); pl != x.end() && pl->is_object()) p.productSlug = JsonString(*pl, "slug");
        if (const auto t = x.find("tags"); t != x.end() && t->is_array())
            for (const auto& tag : *t)
                if (tag.is_string()) p.tags.push_back(tag.get<std::string>());
        out[p.id] = std::move(p);
    }
    return out;
}

bool CanUpdatePreset(const UploadConfig& c, const MyPreset& p, const std::string& pluginFormat)
{
    return c.updates && p.revision > 0 && p.status != "rejected" && p.presetFormat == (pluginFormat == "vst3" ? "vstpreset" : "clap-preset");
}

std::vector<UploadConfig::Render> RendersToMake(const UploadConfig& config, const std::string& categoryPhrase, int categoryRoot, const UploadSequence* sequence)
{
    const PhraseBook& book = config.phrases;
    const std::string preview = KnowsPhrase(book, categoryPhrase) ? categoryPhrase : "arp-chord";
    auto make = [&](const std::string& name, const std::string& phrase, int root) {
        UploadConfig::Render r{name, phrase, std::clamp(root, 0, 127)};
        r.notes = NotesOf(book, phrase, r.root);
        r.tailMax = book.tailMax;
        return r;
    };
    std::vector<UploadConfig::Render> out{make("preview", preview, categoryRoot)};
    if (sequence)
    {
        UploadConfig::Render& r = out.front();
        r.sequence = sequence->id;
        r.notes = sequence->notes;
        r.tempo = sequence->tempo;
        r.tailMax = std::clamp(config.previewSeconds - sequence->seconds, 0.0, r.tailMax);
    }
    if (!config.rendersGiven) return out;
    for (const auto& r : config.renders)
    {
        // "preset" names the preset file itself; the preview is there already
        if (r.name == "preview" || r.name == "preset") continue;
        if (std::any_of(out.begin(), out.end(), [&](const UploadConfig::Render& o) { return o.name == r.name; })) continue;
        if (r.phrase == "category") out.push_back(make(r.name, preview, categoryRoot));
        else if (KnowsPhrase(book, r.phrase)) out.push_back(make(r.name, r.phrase, r.root));
        else continue; // a phrase neither sent nor known: skipped, the server makes do without it
        out.back().tempo = r.tempo;
    }
    return out;
}

nlohmann::json UploadRequestBody(const PresetUpload& u)
{
    nlohmann::json body = {
        {"preset", {{"filename", u.filename}, {"size_bytes", u.preset.size()}, {"sha256", Sha256(u.preset)}}},
        {"plugin", {{"format", u.pluginFormat}, {"id", u.pluginId}, {"name", u.pluginName}, {"vendor", u.pluginVendor}, {"version", u.pluginVersion}}},
        {"metadata",
         {{"title", u.title},
          {"description", u.description},
          {"category", u.category},
          {"tags", u.tags},
          {"license", u.license},
          {"public", u.makePublic},
          {"phrase", u.phrase},
          {"root", u.root}}},
        {"rights", true},
    };
    if (!u.sequence.empty())
    {
        body["metadata"]["sequence"] = u.sequence;
        body["metadata"].erase("phrase");
        body["metadata"].erase("root");
    }
    if (!u.assetId.empty())
    {
        // an update keeps the preset's license and whether it is public
        body["asset_id"] = u.assetId;
        body["base_revision"] = u.baseRevision;
        body["metadata"].erase("license");
        body["metadata"].erase("public");
    }
    if (!u.previewWav.empty()) body["preview"] = {{"size_bytes", u.previewWav.size()}, {"sha256", Sha256(u.previewWav)}};
    nlohmann::json renders = nlohmann::json::array();
    for (const auto& r : u.renders)
        if (!r.wav.empty()) renders.push_back({{"name", r.name}, {"size_bytes", r.wav.size()}, {"sha256", Sha256(r.wav)}});
    if (!renders.empty()) body["renders"] = std::move(renders);
    return body;
}

const std::vector<uint8_t>* UploadFileBytes(const PresetUpload& u, const std::string& role)
{
    if (role == "preset") return &u.preset;
    if (role == "preview") return u.previewWav.empty() ? nullptr : &u.previewWav;
    for (const auto& r : u.renders)
        if (r.name == role && !r.wav.empty()) return &r.wav;
    return nullptr;
}

} // namespace scc
