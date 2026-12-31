#include "mcp_hub.h"

#include "build_date.h"
#include "chameleon_plugin.h"
#include "cloud_session.h"
#include "host/sound_analysis.h"
#include "listen.h"
#include "patch_info.h"
#include "phrase_book.h"
#include "mcp_server.h"
#include "plugin_info.h"
#include "plugin_registry.h"
#include "product_match.h"
#include "settings.h"
#include "synth_profile.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <complex>
#include <cstdio>
#include <ctime>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>

namespace scc
{
namespace
{
/// The sound's name for the title of a synth's message box: the patch's own, else the preset's.
std::string SoundName(const std::vector<uint8_t>& state, const std::string& presetTitle)
{
    std::string name = ReadPatchInfo(state).name;
    if (name.empty()) name = presetTitle;
    return name.empty() ? "an unnamed patch" : name;
}
} // namespace

using nlohmann::json;

namespace
{

constexpr int kRate = 48000;
constexpr int kBlock = 512;
constexpr size_t kMaxNotes = 128;
constexpr double kMaxNotesEnd = 20.0; ///< seconds: the last note-off
constexpr double kMaxTail = 8.0;
constexpr size_t kMaxChanges = 256;
constexpr size_t kMaxSnapshots = 32;

std::string Lower(std::string s)
{
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/// Every word of query is in text (case ignored).
bool Matches(const std::string& text, const std::string& query)
{
    const std::string t = Lower(text);
    size_t pos = 0;
    const std::string q = Lower(query);
    while (pos < q.size())
    {
        const size_t space = std::min(q.find(' ', pos), q.size());
        if (space > pos && t.find(q.substr(pos, space - pos)) == std::string::npos) return false;
        pos = space + 1;
    }
    return true;
}

/// Whether text is valid UTF-8 (a JSON string carries it as it is).
bool IsUtf8(const std::string& text)
{
    for (size_t i = 0; i < text.size();)
    {
        const auto c = static_cast<unsigned char>(text[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + n > text.size()) return false;
        for (size_t k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}

json Ok(const json& value) { return {{"content", json::array({mcp::TextContent(value.dump(-1, ' ', false, json::error_handler_t::replace))})}, {"isError", false}}; }

std::string PluginKey(const host::PluginDesc& d) { return std::string(host::FormatName(d.format)) + "|" + d.path + "|" + d.id; }

json SynthJson(const host::PluginDesc& d)
{
    return {{"name", d.name}, {"vendor", d.vendor}, {"version", d.version}, {"format", host::FormatName(d.format)}, {"id", d.id}};
}

double Snap(const host::ParamInfo& p, double v)
{
    v = std::clamp(v, std::min(p.min, p.max), std::max(p.min, p.max));
    if (p.whole && p.steps > 0 && p.max > p.min) v = p.min + std::round((v - p.min) / (p.max - p.min) * p.steps) * (p.max - p.min) / p.steps;
    return v;
}

/// The first number in a display text ("12", "-3.5 dB", "1.2 kHz" = 1200), or false.
bool TextNumber(const std::string& text, double& out)
{
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char c = text[i];
        if (!(std::isdigit(static_cast<unsigned char>(c)) || ((c == '-' || c == '+' || c == '.') && i + 1 < text.size() &&
                                                                 (std::isdigit(static_cast<unsigned char>(text[i + 1])) || text[i + 1] == '.'))))
            continue;
        char* end = nullptr;
        out = std::strtod(text.c_str() + i, &end);
        if (end == text.c_str() + i) return false;
        while (*end == ' ') ++end;
        if (*end == 'k' || *end == 'K') out *= 1000;
        return true;
    }
    return false;
}

/// A parameter value for a display text. The synth's own parser comes first, checked by showing
/// its answer again: Vital's CLAP parameters run 0..1 but parse "12" as 12. When that does not
/// hold, a number is found by bisection over what the synth displays (which must grow or shrink
/// with the value).
bool ValueForText(host::HostedPlugin& plugin, const host::ParamInfo& info, const std::string& text, double& value)
{
    const double lo = std::min(info.min, info.max), hi = std::max(info.min, info.max);
    double want = 0;
    const bool numeric = TextNumber(text, want);
    auto shown = [&](double v, double& number) {
        std::string t;
        return plugin.ParamToText(info.id, v, t) && TextNumber(t, number);
    };
    auto close = [&](double got) { return std::fabs(got - want) <= std::max(1e-6, std::fabs(want) * 0.002); };
    double v = 0;
    if (plugin.ParamFromText(info.id, text, v) && v >= lo - 1e-9 && v <= hi + 1e-9)
    {
        double got = 0;
        if (!numeric || !shown(v, got) || close(got))
        {
            value = v;
            return true;
        }
    }
    if (!numeric) return false;
    double atLo = 0, atHi = 0;
    if (!shown(lo, atLo) || !shown(hi, atHi) || atLo == atHi) return false;
    if (want < std::min(atLo, atHi) - 1e-9 || want > std::max(atLo, atHi) + 1e-9) return false;
    double a = lo, b = hi;
    const bool rising = atHi > atLo;
    for (int i = 0; i < 60; ++i)
    {
        const double mid = 0.5 * (a + b);
        double got = 0;
        if (!shown(mid, got)) return false;
        if ((got < want) == rising) a = mid;
        else b = mid;
    }
    double got = 0;
    for (const double candidate : {a, b, Snap(info, 0.5 * (a + b))})
        if (shown(candidate, got) && close(got))
        {
            value = candidate;
            return true;
        }
    value = 0.5 * (a + b); // the display rounds: the nearest the bisection reached
    return shown(value, got) && std::fabs(got - want) <= std::max(0.01, std::fabs(want) * 0.02);
}

int ArgInt(const json& args, const char* key, int def)
{
    if (!args.contains(key) || args[key].is_null()) return def;
    if (!args[key].is_number()) throw std::runtime_error(std::string("\"") + key + "\" must be a number");
    return args[key].get<int>();
}

double ArgDouble(const json& args, const char* key, double def)
{
    if (!args.contains(key) || args[key].is_null()) return def;
    if (!args[key].is_number()) throw std::runtime_error(std::string("\"") + key + "\" must be a number");
    return args[key].get<double>();
}

std::string ArgString(const json& args, const char* key)
{
    if (!args.contains(key) || args[key].is_null()) return {};
    if (!args[key].is_string()) throw std::runtime_error(std::string("\"") + key + "\" must be a string");
    return args[key].get<std::string>();
}

bool ArgFlag(const json& args, const char* key)
{
    if (!args.contains(key) || args[key].is_null()) return false;
    if (!args[key].is_boolean()) throw std::runtime_error(std::string("\"") + key + "\" must be true or false");
    return args[key].get<bool>();
}

/// Files the assistant exchanges with Chameleon (export_state, import_state): only here
std::filesystem::path ExchangeFolder()
{
    const auto dir = std::filesystem::u8path(CloudSession::DataFolder()) / "mcp" / "files";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

/// A file in the exchange folder, by name or by a full path that is inside it.
std::filesystem::path ExchangeFile(const std::string& given)
{
    if (given.empty()) throw std::runtime_error("\"file\" is needed");
    const auto dir = std::filesystem::weakly_canonical(ExchangeFolder());
    auto path = std::filesystem::u8path(given);
    if (!path.is_absolute()) path = dir / path;
    std::error_code ec;
    path = std::filesystem::weakly_canonical(path, ec);
    const auto rel = path.lexically_relative(dir);
    if (ec || rel.empty() || rel.native()[0] == '.' || rel.has_parent_path())
        throw std::runtime_error("files go in " + dir.u8string() + " (a name, or a path inside that folder)");
    return path;
}

std::string HexDump(const std::vector<uint8_t>& data, size_t offset, size_t length)
{
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (size_t row = offset; row < std::min(data.size(), offset + length); row += 16)
    {
        char addr[16];
        std::snprintf(addr, sizeof addr, "%08zx  ", row);
        out += addr;
        std::string text;
        for (size_t i = row; i < row + 16; ++i)
        {
            if (i < data.size() && i < offset + length)
            {
                out += digits[data[i] >> 4];
                out += digits[data[i] & 15];
                out += ' ';
                text += data[i] >= 32 && data[i] < 127 ? char(data[i]) : '.';
            }
            else
                out += "   ";
        }
        out += " " + text + "\n";
    }
    return out;
}

/// Synth profiles: the built-in ones, and files in this folder (same id: the file wins)
std::string ProfilesFolder() { return (std::filesystem::u8path(CloudSession::DataFolder()) / "profiles").u8string(); }

/// The last answer of GET /v1/synth-profiles, for when sample.cloud is out of reach.
std::filesystem::path ProfilesCacheFile() { return std::filesystem::u8path(CloudSession::DataFolder()) / "synth-profiles.json"; }

/// A note given as "C3", "F#2", 48 or "48".
int NoteArg(const json& v)
{
    int n = -1;
    if (v.is_number_integer()) n = v.get<int>();
    else if (v.is_string() && host::ParseNoteName(v.get<std::string>(), n)) return n;
    if (n < 0 || n > 127) throw std::runtime_error("a note is a name like \"C3\" or \"F#2\" (C4 = MIDI 60) or a MIDI number 0..127");
    return n;
}

} // namespace

McpHub& McpHub::Instance()
{
    static McpHub hub;
    return hub;
}

json RenderResources(const std::string& method, const json& params);

McpHub::Renderer::~Renderer()
{
    cancel = true;
    if (thread.joinable()) thread.join();
    if (plugin && plugin->IsActive()) plugin->Deactivate();
}

// ---------------------------------------------------------------------------- instances

void McpHub::Register(ChameleonPlugin* plugin)
{
    auto e = std::make_unique<Entry>();
    e->id = m_nextId++;
    e->plugin = plugin;
    plugin->m_mcpId = e->id;
    m_entries.push_back(std::move(e));
    if (!m_toolsSet)
    {
        mcp::Server::Instance().SetTools(Tools(), Instructions());
        mcp::Server::Instance().SetResources(RenderResources);
        m_toolsSet = true;
    }
    if (m_entries.size() == 1) ApplySettings();
}

void McpHub::Unregister(ChameleonPlugin* plugin)
{
    const auto it = std::find_if(m_entries.begin(), m_entries.end(), [&](const auto& e) { return e->plugin == plugin; });
    if (it == m_entries.end()) return;
    const uint32_t id = (*it)->id;
    for (auto op = m_ops.begin(); op != m_ops.end();)
        if (op->instance == id)
        {
            op->reply(mcp::ToolError("Chameleon instance " + std::to_string(id) + " was closed"));
            op = m_ops.erase(op);
        }
        else
            ++op;
    m_entries.erase(it); // its renderer stops and joins
    if (m_entries.empty()) mcp::Server::Instance().Stop();
}

void McpHub::ApplySettings()
{
    // SCC_MCP_PORT and SCC_MCP_TOKEN (for tests and scripts): a server with them whatever the
    // settings say, and the settings stay as they are
    const char* envPort = std::getenv("SCC_MCP_PORT");
    const char* envToken = std::getenv("SCC_MCP_TOKEN");
    if (envPort && *envPort && envToken && std::strlen(envToken) >= 16)
    {
        mcp::Server::Instance().Configure(!m_entries.empty(), std::atoi(envPort), envToken);
        return;
    }
    Settings s = GetSettings();
    if (s.mcpEnabled && s.mcpToken.empty())
    {
        s.mcpToken = mcp::NewToken();
        SetSettings(s);
    }
    mcp::Server::Instance().Configure(s.mcpEnabled && !m_entries.empty(), s.mcpPort, s.mcpToken);
}

McpHub::Entry* McpHub::ById(uint32_t id)
{
    for (auto& e : m_entries)
        if (e->id == id) return e.get();
    return nullptr;
}

McpHub::Entry* McpHub::Find(const json& args, std::string& error)
{
    if (m_entries.empty())
    {
        error = "no Chameleon instance is open";
        return nullptr;
    }
    if (args.contains("instance") && !args["instance"].is_null())
    {
        if (Entry* e = args["instance"].is_number_integer() ? ById(args["instance"].get<uint32_t>()) : nullptr) return e;
        error = "there is no Chameleon instance " + args["instance"].dump() + "; get_status lists them";
        return nullptr;
    }
    if (m_entries.size() == 1) return m_entries.front().get();
    Entry* withEditor = nullptr;
    int editors = 0;
    for (auto& e : m_entries)
        if (e->plugin->m_editor) withEditor = e.get(), ++editors;
    return editors == 1 ? withEditor : m_entries.back().get();
}

void McpHub::Touched(Entry& e, const std::vector<uint32_t>& ids)
{
    const ChameleonPlugin& p = *e.plugin;
    if (e.touchedFor != p.m_hosted.get() || e.touchedPreset != p.m_preset.path)
    {
        e.touched.clear();
        e.touchedFor = p.m_hosted.get();
        e.touchedPreset = p.m_preset.path;
    }
    e.touched.insert(ids.begin(), ids.end());
}

// ---------------------------------------------------------------------------- dispatch

void McpHub::Pump()
{
    for (auto& call : mcp::Server::Instance().TakeCalls()) Dispatch(call.name, call.args, call.reply);
    if (m_ops.empty()) return;
    std::vector<Op> ops;
    ops.swap(m_ops);
    const auto now = Clock::now();
    std::vector<Op> keep;
    for (auto& op : ops)
    {
        bool done = true;
        try
        {
            done = op.step(now >= op.deadline);
        }
        catch (const std::exception& ex)
        {
            op.reply(mcp::ToolError(ex.what()));
        }
        if (!done) keep.push_back(std::move(op));
    }
    // ops a step added while running go after the ones that were there
    for (auto& op : m_ops) keep.push_back(std::move(op));
    m_ops = std::move(keep);
}

void McpHub::Dispatch(const std::string& name, const json& args, Reply reply)
{
    try
    {
        if (name == "get_status") return reply(Ok(GetStatus()));
        if (name == "list_synths") return reply(Ok(ListSynths(args)));
        std::string error;
        Entry* e = Find(args, error);
        if (!e) return reply(mcp::ToolError(error));
        if (name == "load_synth") return reply(Ok(LoadSynth(*e, args)));
        if (name == "list_cloud_synths") return ListCloudSynths(*e, args, reply);
        if (name == "search_cloud_presets") return SearchCloudPresets(*e, args, reply);
        if (name == "load_cloud_preset") return LoadCloudPreset(*e, args, reply);
        if (name == "list_my_cloud_presets") return ListMyCloudPresets(*e, args, reply);
        if (name == "set_cloud_preset_tags") return SetCloudPresetTags(*e, args, reply);
        if (name == "upload_preset") return UploadPreset(*e, args, reply);
        if (name == "fill_upload_form") return FillUploadForm(*e, args, reply);
        if (!e->plugin->m_hosted) return reply(mcp::ToolError("no synth is loaded in instance " + std::to_string(e->id) + ": load_synth first"));
        if (name == "list_parameters") return reply(Ok(ListParameters(*e, args)));
        if (name == "set_parameters") return SetParameters(*e, args, reply);
        // the tools that play phrases or read the synth's state through its profile
        static const std::set<std::string> cloudData = {"render", "render_batch", "listen", "describe_patch", "edit_collection", "dump_state",
                                                        "list_assets", "set_asset", "read_asset", "set_state_values"};
        if (cloudData.count(name))
            return WithCloudData(*e, reply, [this, name, args](Entry& e, Reply reply) {
                try
                {
                    if (name == "render") return Render(e, args, reply);
                    if (name == "render_batch") return RenderBatch(e, args, reply);
                    if (name == "listen") return Listen(e, args, reply);
                    if (name == "describe_patch") return reply(Ok(DescribePatch(e, args)));
                    if (name == "edit_collection") return EditCollection(e, args, reply);
                    if (name == "dump_state") return reply(Ok(DumpState(e, args)));
                    if (name == "list_assets") return reply(Ok(ListAssets(e, args)));
                    if (name == "set_asset") return SetAsset(e, args, reply);
                    if (name == "read_asset") return reply(Ok(ReadAsset(e, args)));
                    return SetStateValues(e, args, reply);
                }
                catch (const std::exception& ex)
                {
                    reply(mcp::ToolError(ex.what()));
                }
            });
        if (name == "read_render") return reply(ReadRender(args));
        if (name == "compare_renders") return reply(Ok(CompareRenders(args)));
        if (name == "snapshot") return reply(Ok(Snapshot(*e, args)));
        if (name == "set_preset_name") return reply(Ok(SetPresetName(*e, args)));
        if (name == "export_state") return reply(Ok(ExportState(*e, args)));
        if (name == "import_state") return ImportState(*e, args, reply);
        reply(mcp::ToolError("unknown tool: " + name));
    }
    catch (const std::exception& ex)
    {
        reply(mcp::ToolError(ex.what()));
    }
}

// ---------------------------------------------------------------------------- tools

json McpHub::GetStatus()
{
    json instances = json::array();
    std::string unused;
    const Entry* def = Find(json::object(), unused);
    for (auto& e : m_entries)
    {
        const ChameleonPlugin& p = *e->plugin;
        json i = {{"instance", e->id}, {"default", e.get() == def}, {"editor_open", p.m_editor != nullptr}, {"audio_active", p.m_active}};
        if (p.m_hosted)
        {
            i["synth"] = SynthJson(p.m_hosted->Desc());
            i["parameter_count"] = p.m_params.size();
        }
        else
            i["synth"] = nullptr;
        if (!p.m_preset.title.empty()) i["preset"] = p.m_preset.title;
        if (p.m_active) i["daw_sample_rate"] = p.m_sampleRate;
        if (p.m_hosted)
        {
            // the Upload page as the window has it, so nobody needs to look at the window
            i["upload"] = UploadStatus(*e);
            const UploadDraft d = p.GetUploadDraft();
            if (!d.Empty())
            {
                std::vector<std::string> tags;
                for (size_t a = 0; a <= d.tags.size();)
                {
                    const size_t b = std::min(d.tags.find(',', a), d.tags.size());
                    tags.push_back(d.tags.substr(a, b - a));
                    a = b + 1;
                }
                json form = {{"title", d.title},     {"category", d.category}, {"tags", CleanTags(tags, 100)}, {"description", d.description},
                             {"license", d.license}, {"public", d.makePublic}};
                if (!d.author.empty()) form["author"] = d.author;
                if (!d.updateId.empty()) form["updates"] = d.updateId; // the preset the sound replaces
                form["for_current_sound"] = d.openedFor == e->plugin->UploadKey(e->plugin->CurrentUploadDefaults());
                i["upload_form"] = form;
            }
        }
        json snaps = json::array();
        for (auto& [name, bytes] : e->snapshots) snaps.push_back(name);
        i["snapshots"] = snaps;
        instances.push_back(i);
    }
    return {{"chameleon_version", SCC_VERSION}, {"chameleon_built", std::string(kBuildDate)}, {"instances", instances}};
}

json McpHub::ListSynths(const json& args)
{
    const std::string query = ArgString(args, "query");
    std::map<std::string, json> byName;
    for (const auto& d : PluginRegistry::Instance().Plugins(true))
    {
        if (!query.empty() && !Matches(d.name + " " + d.vendor, query)) continue;
        json& s = byName[Lower(d.name) + "|" + Lower(d.vendor)];
        if (s.is_null()) s = {{"name", d.name}, {"vendor", d.vendor}, {"formats", json::array()}};
        s["formats"].push_back({{"format", host::FormatName(d.format)}, {"id", d.id}, {"version", d.version}});
    }
    json out = json::array();
    for (auto& [k, s] : byName) out.push_back(s);
    return {{"synths", out}, {"note", "load_synth takes a name or an id; scanning goes on in the background, so a synth installed just now may show later"}};
}

json McpHub::LoadSynth(Entry& e, const json& args)
{
    const std::string id = ArgString(args, "id"), name = ArgString(args, "name");
    std::string format = Lower(ArgString(args, "format"));
    if (id.empty() && name.empty()) throw std::runtime_error("give \"name\" or \"id\" (list_synths lists them)");
    if (format.empty()) format = GetSettings().preferFormat.empty() ? "clap" : GetSettings().preferFormat;
    const auto all = PluginRegistry::Instance().Plugins(true);
    std::vector<const host::PluginDesc*> found;
    for (const auto& d : all)
        if (!id.empty() ? d.id == id : Lower(d.name) == Lower(name)) found.push_back(&d);
    if (found.empty() && !name.empty())
        for (const auto& d : all)
            if (Matches(d.name, name)) found.push_back(&d);
    if (found.empty()) throw std::runtime_error("no installed synth matches; list_synths lists them");
    std::set<std::string> names;
    for (auto* d : found) names.insert(d->name);
    if (names.size() > 1)
    {
        std::string list;
        for (auto& n : names) list += (list.empty() ? "" : ", ") + n;
        throw std::runtime_error("several synths match: " + list);
    }
    const host::PluginDesc* pick = found.front();
    for (auto* d : found)
        if (host::FormatName(d->format) == format) pick = d;
    std::string error;
    if (!e.plugin->LoadHosted(*pick, error)) throw std::runtime_error("cannot load " + pick->name + ": " + error);
    return {{"instance", e.id}, {"loaded", SynthJson(*pick)}, {"parameter_count", e.plugin->m_params.size()}};
}

json McpHub::ListParameters(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    host::HostedPlugin& h = *p.m_hosted;
    const std::string query = ArgString(args, "query");
    const bool changedOnly = args.value("changed_only", false);
    const int offset = std::max(0, ArgInt(args, "offset", 0));
    const int limit = std::clamp(ArgInt(args, "limit", 150), 1, 1000);
    json list = json::array();
    int matched = 0;
    for (const auto& info : p.m_params)
    {
        if (!query.empty() && !Matches(info.name, query)) continue;
        double v = info.def;
        h.GetParamValue(info.id, v);
        if (changedOnly && std::fabs(v - info.def) <= 1e-6 * std::max(1e-9, std::fabs(info.max - info.min))) continue;
        if (matched++ < offset || int(list.size()) >= limit) continue;
        std::string text;
        h.ParamToText(info.id, v, text);
        json j = {{"id", info.id}, {"name", info.name}, {"value", v}, {"text", text}, {"min", info.min}, {"max", info.max}, {"default", info.def}};
        if (info.steps > 0)
        {
            j["steps"] = info.steps;
            if (info.steps <= 32)
            {
                json opts = json::array();
                for (uint32_t s = 0; s <= info.steps; ++s)
                {
                    const double sv = info.min + (info.max - info.min) * s / info.steps;
                    std::string st;
                    h.ParamToText(info.id, sv, st);
                    opts.push_back({{"value", sv}, {"text", st}});
                }
                j["options"] = opts;
            }
        }
        list.push_back(j);
    }
    return {{"instance", e.id},
            {"synth", h.Desc().name},
            {"format", host::FormatName(h.Desc().format)},
            {"total_matching", matched},
            {"offset", offset},
            {"parameters", list},
            {"value_units", h.Desc().format == host::Format::Vst3 ? "VST3: every value is normalized 0..1; text is what the synth shows"
                                                                   : "CLAP: plain values in the synth's own range (min..max); text is what the synth shows"}};
}

void McpHub::AfterApplied(Entry& e, Reply reply, std::function<void(bool, Reply)> then, int timeoutMs)
{
    const uint32_t id = e.id;
    const uint64_t target = e.plugin->m_mcpPushed;
    bool applied = false;
    Op op;
    op.instance = id;
    op.deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    op.reply = reply;
    // done once the audio thread took them, and one more idle later (a VST3 controller hears of
    // them in the hosted plugin's idle)
    op.step = [this, id, target, applied, then, reply](bool timedOut) mutable {
        Entry* e = ById(id);
        if (!e) return true;
        if (applied || timedOut)
        {
            then(!applied, reply);
            return true;
        }
        applied = e->plugin->m_mcpApplied.load() >= target;
        return false;
    };
    m_ops.push_back(std::move(op));
}

void McpHub::SetParameters(Entry& e, const json& args, Reply reply)
{
    ChameleonPlugin& p = *e.plugin;
    if (!args.contains("changes") || !args["changes"].is_array() || args["changes"].empty())
        throw std::runtime_error("\"changes\" is a list of {\"id\" or \"name\", \"value\" or \"text\"}");
    if (args["changes"].size() > kMaxChanges) throw std::runtime_error("at most " + std::to_string(kMaxChanges) + " changes at a time");
    std::map<std::string, std::vector<size_t>> byName;
    for (size_t i = 0; i < p.m_params.size(); ++i) byName[Lower(p.m_params[i].name)].push_back(i);

    std::vector<host::ParamChange> changes;
    std::vector<uint32_t> ids;
    for (const auto& c : args["changes"])
    {
        if (!c.is_object()) throw std::runtime_error("each change is an object");
        size_t index = 0;
        if (c.contains("id"))
        {
            const auto found = c["id"].is_number_integer() ? p.m_paramIndex.find(c["id"].get<uint32_t>()) : p.m_paramIndex.end();
            if (found == p.m_paramIndex.end()) throw std::runtime_error("no parameter with id " + c["id"].dump());
            index = found->second;
        }
        else if (c.contains("name") && c["name"].is_string())
        {
            const auto found = byName.find(Lower(c["name"].get<std::string>()));
            if (found == byName.end()) throw std::runtime_error("no parameter named \"" + c["name"].get<std::string>() + "\"; list_parameters with a query finds it");
            if (found->second.size() > 1) throw std::runtime_error("several parameters are named \"" + c["name"].get<std::string>() + "\": use the id");
            index = found->second.front();
        }
        else
            throw std::runtime_error("each change needs \"id\" or \"name\"");
        const host::ParamInfo& info = p.m_params[index];
        double v = 0.0;
        if (c.contains("value") && c["value"].is_number())
            v = c["value"].get<double>();
        else if (c.contains("text") && c["text"].is_string())
        {
            if (!ValueForText(*p.m_hosted, info, c["text"].get<std::string>(), v))
                throw std::runtime_error(info.name + " does not take the text \"" + c["text"].get<std::string>() + "\"; give a value");
        }
        else
            throw std::runtime_error("each change needs a number \"value\" or a \"text\"");
        changes.push_back({0, info.id, Snap(info, v)});
        ids.push_back(info.id);
    }

    if (p.m_active && p.m_hosted->IsActive())
    {
        // the audio thread plays them first in its next block (or a flush the host runs)
        for (const auto& c : changes)
            if (p.m_mcpChanges.Push(c)) ++p.m_mcpPushed;
        p.m_hostRequests.RequestParamFlush();
    }
    else
    {
        std::lock_guard<std::mutex> lock(p.m_audioMutex);
        host::EditSink none{nullptr, 0, 0};
        if (p.m_live) p.m_live->FlushParams(changes.data(), uint32_t(changes.size()), none);
    }
    Touched(e, ids);
    p.m_hostedParamsChanged.fetch_or(1); // the host reads the slots' values again
    p.MarkDirty();

    AfterApplied(e, reply, [this, id = e.id, changes](bool timedOut, Reply reply) {
        Entry* e = ById(id);
        if (!e || !e->plugin->m_hosted) return reply(mcp::ToolError("the synth went away"));
        ChameleonPlugin& p = *e->plugin;
        json out = json::array();
        for (const auto& c : changes)
        {
            const auto found = p.m_paramIndex.find(c.id);
            double v = c.value;
            p.m_hosted->GetParamValue(c.id, v);
            std::string text;
            p.m_hosted->ParamToText(c.id, v, text);
            out.push_back({{"id", c.id}, {"name", found != p.m_paramIndex.end() ? p.m_params[found->second].name : ""}, {"value", v}, {"text", text}});
        }
        json r = {{"instance", id}, {"changed", out}};
        if (timedOut)
            r["note"] = "the DAW has not processed audio since: the values are queued and apply when it does (render uses them anyway)";
        reply(Ok(r));
    });
}

json McpHub::Snapshot(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    const std::string action = ArgString(args, "action"), name = ArgString(args, "name");
    auto names = [&] {
        json n = json::array();
        for (auto& [k, v] : e.snapshots) n.push_back(k);
        return n;
    };
    if (action == "list") return {{"instance", e.id}, {"snapshots", names()}};
    if (name.empty()) throw std::runtime_error("\"name\" is needed");
    if (action == "save")
    {
        if (!e.snapshots.count(name) && e.snapshots.size() >= kMaxSnapshots) throw std::runtime_error("at most 32 snapshots: delete one");
        std::vector<uint8_t> st;
        if (!p.m_hosted->SaveState(st)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
        e.snapshots[name] = std::move(st);
        return {{"instance", e.id}, {"saved", name}, {"snapshots", names()}};
    }
    const auto it = e.snapshots.find(name);
    if (it == e.snapshots.end()) throw std::runtime_error("no snapshot \"" + name + "\"; there are: " + names().dump());
    if (action == "delete")
    {
        e.snapshots.erase(it);
        return {{"instance", e.id}, {"deleted", name}, {"snapshots", names()}};
    }
    if (action == "restore")
    {
        p.m_hosted->NameNext("snapshot " + name);
        if (!p.m_hosted->LoadState(it->second)) throw std::runtime_error(p.m_hosted->Desc().name + " did not take the snapshot back");
        e.touched.clear();
        p.m_hostedParamsChanged.fetch_or(1);
        p.MarkDirty();
        return {{"instance", e.id}, {"restored", name}};
    }
    throw std::runtime_error("\"action\" is save, restore, delete or list");
}

json McpHub::SetPresetName(Entry& e, const json& args)
{
    bool inSynth = false;
    std::string error;
    if (!e.plugin->RenamePreset(ArgString(args, "name"), inSynth, error)) throw std::runtime_error(error);
    json r = {{"instance", e.id}, {"preset", e.plugin->Preset().title}, {"in_synth", inSynth}};
    r["note"] = inSynth ? "the synth shows the name too, and its saved presets carry it"
                        : e.plugin->m_hosted->Desc().name + " keeps no name Chameleon can change; Chameleon's title and the upload form use it";
    return r;
}

// ---------------------------------------------------------------------------- synth profiles

namespace
{

struct ProfiledState
{
    std::vector<SynthProfile> profiles;
    const SynthProfile* profile = nullptr;
    std::unique_ptr<PatchDoc> doc;
    std::vector<std::string> problems;
};

/// The hosted synth's profile and its own state decoded by it (doc stays null without a profile).
ProfiledState Profiled(ChameleonPlugin& p)
{
    ProfiledState s;
    s.profiles = LoadProfiles(ProfilesFolder(), &s.problems);
    s.profile = MatchProfile(s.profiles, p.Hosted()->Desc());
    if (!s.profile) return s;
    std::vector<uint8_t> own;
    if (!p.Hosted()->SaveOwnState(own)) throw std::runtime_error(p.Hosted()->Desc().name + " did not save its state");
    std::string error;
    s.doc = DecodePatch(s.profile->j.value("container", ""), own, error);
    if (!s.doc) throw std::runtime_error("the " + s.profile->title + " profile does not fit this state: " + error);
    return s;
}

} // namespace

json McpHub::DescribePatch(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    ProfiledState s = Profiled(p);
    json r;
    if (!s.profile)
    {
        r = {{"profile", nullptr},
             {"note", "Chameleon has no profile for " + p.m_hosted->Desc().name +
                          ", so the structure of its patch (modulation routes, wavetables...) is not described. Its parameters are in "
                          "list_parameters. Before deciding something cannot be done, read its state with dump_state: JSON and XML "
                          "states show as text (path narrows it to a part), others as bytes. set_state_values changes values found "
                          "there; export_state with inline: true and import_state with text move the whole state."},
             {"profiles_folder", ProfilesFolder()}};
    }
    else
    {
        DescribeOptions o;
        o.vocabularies = ArgFlag(args, "vocabularies");
        o.vocabularyQuery = ArgString(args, "vocabulary_query");
        o.emptyItems = ArgFlag(args, "include_free");
        r = scc::DescribePatch(*s.profile, *s.doc, o);
    }
    if (!s.problems.empty()) r["profile_problems"] = s.problems;
    r["instance"] = e.id;
    r["preset"] = p.m_preset.title;
    return r;
}

void McpHub::EditCollection(Entry& e, const json& args, Reply reply)
{
    ChameleonPlugin& p = *e.plugin;
    ProfiledState s = Profiled(p);
    if (!s.profile) throw std::runtime_error("Chameleon has no profile for " + p.m_hosted->Desc().name + ", so it cannot change its structure");
    ItemEdit edit;
    edit.collection = ArgString(args, "collection");
    edit.index = ArgInt(args, "index", -1);
    edit.clear = ArgFlag(args, "clear");
    if (args.contains("set") && !args["set"].is_null())
    {
        if (!args["set"].is_object()) throw std::runtime_error("\"set\" is an object: field -> value");
        edit.set = args["set"];
    }
    int index = -1;
    std::string error;
    const bool elements = IsElementCollection(*s.profile, edit.collection);
    // an element item cleared without set goes away: remember it to check it stays gone
    const json removed = elements && edit.clear && edit.set.empty() && edit.index >= 0 ? ReadItem(*s.profile, *s.doc, edit.collection, edit.index) : json();
    if (!scc::EditCollection(*s.profile, *s.doc, edit, index, error)) throw std::runtime_error(error);

    // into the synth, then read back: a synth may refuse a value or move a connection to another slot
    std::vector<uint8_t> before;
    if (!p.m_hosted->SaveState(before)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    const SynthProfile profile = *s.profile;
    LoadAndCheck(e, s.doc->Encode(), reply, [profile, edit, index, removed, before](Entry& e, const std::vector<uint8_t>& now, bool last) -> json {
        std::string error;
        std::unique_ptr<PatchDoc> after = DecodePatch(profile.j.value("container", ""), now, error);
        if (after && !removed.is_null() && !ItemPresent(profile, *after, edit.collection, removed))
            return {{"instance", e.id}, {"collection", edit.collection}, {"removed", removed}};
        int found = -1;
        if (after && removed.is_null())
        {
            if (ItemMatches(profile, *after, edit, index)) found = index;
            else if (!edit.set.empty())
                for (int i = 0; i < 4096 && found < 0; ++i)
                {
                    if (ReadItem(profile, *after, edit.collection, i).is_null()) break;
                    if (ItemMatches(profile, *after, edit, i)) found = i;
                }
        }
        if (found >= 0) return {{"instance", e.id}, {"collection", edit.collection}, {"index", found}, {"item", ReadItem(profile, *after, edit.collection, found)}};
        if (!last) return nullptr;
        e.plugin->m_hosted->LoadState(before);
        throw std::runtime_error(e.plugin->m_hosted->Desc().name + " did not keep the change; its state is back as it was");
    });
}

json McpHub::ListAssets(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    ProfiledState s = Profiled(p);
    const std::string kind = ArgString(args, "kind");
    if (!s.profile)
        throw std::runtime_error("Chameleon has no profile for " + p.m_hosted->Desc().name + ", so it does not know its assets" +
                                 (kind == "presets" ? "; presets on sample.cloud: search_cloud_presets" : ""));
    if (kind.empty())
    {
        json r = scc::DescribeAssets(*s.profile, *s.doc);
        if (r.empty()) throw std::runtime_error("the " + s.profile->title + " profile has no assets");
        return {{"instance", e.id}, {"kinds", r}, {"note", "give kind to list its library"}};
    }
    std::vector<std::string> folders;
    std::string error;
    const auto entries = ListAssetLibrary(*s.profile, kind, ArgString(args, "query"), &folders, error);
    if (!error.empty()) throw std::runtime_error(error);
    const int limit = std::clamp(ArgInt(args, "limit", 100), 1, 1000), offset = std::max(0, ArgInt(args, "offset", 0));
    json items = json::array();
    for (int i = offset; i < int(entries.size()) && int(items.size()) < limit; ++i)
    {
        json item = entries[size_t(i)].summary;
        item["id"] = entries[size_t(i)].id;
        items.push_back(item);
    }
    json r = {{"instance", e.id}, {"kind", kind}, {"total", entries.size()}, {"offset", offset}, {"items", items}, {"library_folders", folders}};
    if (folders.empty()) r["note"] = "no library folder of " + s.profile->title + " was found; set_asset with generate still works";
    return r;
}

void McpHub::SetAsset(Entry& e, const json& args, Reply reply)
{
    ChameleonPlugin& p = *e.plugin;
    ProfiledState s = Profiled(p);
    if (!s.profile) throw std::runtime_error("Chameleon has no profile for " + p.m_hosted->Desc().name);
    const std::string kind = ArgString(args, "kind"), slot = ArgString(args, "slot"), id = ArgString(args, "library_id");
    const bool generate = args.contains("generate") && !args["generate"].is_null();
    if (id.empty() == !generate) throw std::runtime_error("give library_id (from list_assets) or generate, not both");
    json asset;
    std::string error, slotName;
    if (generate ? !GenerateAsset(*s.profile, kind, args["generate"], asset, error) : !LoadLibraryAsset(*s.profile, kind, id, asset, error))
        throw std::runtime_error(error);
    if (!scc::SetAsset(*s.profile, *s.doc, kind, slot, asset, slotName, error)) throw std::runtime_error(error);
    const json want = AssetSummary(*s.profile, kind, asset);

    // into the synth, then read back
    std::vector<uint8_t> before;
    if (!p.m_hosted->SaveState(before)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    const SynthProfile profile = *s.profile;
    LoadAndCheck(e, s.doc->Encode(), reply, [profile, kind, slotName, want, before](Entry& e, const std::vector<uint8_t>& state, bool last) -> json {
        std::string error;
        json now;
        if (auto after = DecodePatch(profile.j.value("container", ""), state, error))
        {
            const json slots = scc::DescribeAssets(profile, *after);
            if (slots.contains(kind)) now = slots[kind]["slots"][slotName];
        }
        if (!now.is_null() && now.value("name", json()) == want.value("name", json()) && now.value("keyframes", json()) == want.value("keyframes", json()))
            return {{"instance", e.id}, {"kind", kind}, {"slot", slotName}, {"now", now}};
        if (!last) return nullptr;
        e.plugin->m_hosted->LoadState(before);
        throw std::runtime_error(e.plugin->m_hosted->Desc().name + " did not keep the " + kind + " change; its state is back as it was");
    });
}

json McpHub::DumpState(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    std::vector<SynthProfile> profiles = LoadProfiles(ProfilesFolder());
    const SynthProfile* profile = MatchProfile(profiles, p.m_hosted->Desc());
    std::vector<uint8_t> own;
    if (!p.m_hosted->SaveOwnState(own)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    std::string error;
    std::unique_ptr<PatchDoc> doc;
    if (!ArgFlag(args, "raw")) doc = DecodePatch(profile ? profile->j.value("container", "") : std::string(), own, error);
    json r = {{"instance", e.id}, {"profile", profile ? json(profile->id) : json(nullptr)}, {"bytes", own.size()}};
    if (doc)
    {
        const int maxChars = std::clamp(ArgInt(args, "max_chars", 20000), 100, 200000);
        r["container"] = doc->Container();
        r["text"] = doc->Dump(ArgString(args, "path"), size_t(maxChars), ArgFlag(args, "full_strings") ? 0 : 200);
        return r;
    }
    // raw bytes: a window
    const size_t offset = size_t(std::max(0, ArgInt(args, "offset", 0)));
    const size_t length = size_t(std::clamp(ArgInt(args, "length", 1024), 1, 65536));
    std::string encoding = ArgString(args, "encoding").empty() ? "auto" : ArgString(args, "encoding");
    if (encoding == "auto") // text states (u-he's) as text
    {
        size_t printable = 0;
        for (const uint8_t b : own) printable += (b >= 32 && b < 127) || b == '\n' || b == '\r' || b == '\t' || b >= 0x80;
        encoding = !own.empty() && printable * 100 >= own.size() * 98 ? "text" : "hex";
    }
    r["container"] = "binary";
    if (!error.empty()) r["decoder"] = error;
    r["offset"] = offset;
    r["length"] = std::min(length, own.size() > offset ? own.size() - offset : 0);
    if (encoding == "base64")
    {
        std::vector<uint8_t> part(own.begin() + long(std::min(offset, own.size())), own.begin() + long(std::min(offset + length, own.size())));
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string t;
        for (size_t i = 0; i < part.size(); i += 3)
        {
            const uint32_t v = uint32_t(part[i]) << 16 | (i + 1 < part.size() ? uint32_t(part[i + 1]) << 8 : 0) | (i + 2 < part.size() ? part[i + 2] : 0);
            t += b64[v >> 18 & 63];
            t += b64[v >> 12 & 63];
            t += i + 1 < part.size() ? b64[v >> 6 & 63] : '=';
            t += i + 2 < part.size() ? b64[v & 63] : '=';
        }
        r["base64"] = t;
    }
    else if (encoding == "hex")
        r["hex"] = HexDump(own, offset, length);
    else if (encoding == "text")
        r["text"] = std::string(own.begin() + long(std::min(offset, own.size())), own.begin() + long(std::min(offset + length, own.size())));
    else
        throw std::runtime_error("\"encoding\" is auto, text, hex or base64");
    r["note"] = "export_state writes the whole state to a file to work on; import_state loads a file back";
    return r;
}

json McpHub::ReadAsset(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    ProfiledState s = Profiled(p);
    if (!s.profile) throw std::runtime_error("Chameleon has no profile for " + p.m_hosted->Desc().name);
    const std::string kind = ArgString(args, "kind");
    json asset;
    std::string slotName, error;
    if (!ArgString(args, "library_id").empty())
    {
        if (!LoadLibraryAsset(*s.profile, kind, ArgString(args, "library_id"), asset, error)) throw std::runtime_error(error);
    }
    else if (!GetAsset(*s.profile, *s.doc, kind, ArgString(args, "slot"), asset, slotName, error))
        throw std::runtime_error(error);
    AssetReadOptions o;
    o.harmonics = std::clamp(ArgInt(args, "harmonics", 16), 0, 256);
    o.points = std::clamp(ArgInt(args, "points", 32), 0, 256);
    if (args.contains("frames") && args["frames"].is_array())
        for (const auto& f : args["frames"])
            if (f.is_number_integer()) o.frames.push_back(f.get<int>());
    json r = scc::ReadAsset(*s.profile, kind, asset, o, error);
    if (r.is_null()) throw std::runtime_error(error);
    r["instance"] = e.id;
    r["kind"] = kind;
    if (!slotName.empty()) r["slot"] = slotName;
    return r;
}

void McpHub::SetStateValues(Entry& e, const json& args, Reply reply)
{
    ChameleonPlugin& p = *e.plugin;
    if (!args.contains("values") || !args["values"].is_object() || args["values"].empty())
        throw std::runtime_error("\"values\" is an object: path -> value (paths as dump_state shows them)");
    std::vector<SynthProfile> profiles = LoadProfiles(ProfilesFolder());
    const SynthProfile* profile = MatchProfile(profiles, p.m_hosted->Desc());
    std::vector<uint8_t> own;
    if (!p.m_hosted->SaveOwnState(own)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    std::string error;
    auto doc = DecodePatch(profile ? profile->j.value("container", "") : std::string(), own, error);
    if (!doc) throw std::runtime_error(error + ": use export_state and import_state for this state");
    const json values = args["values"];
    for (auto it = values.begin(); it != values.end(); ++it)
    {
        json now;
        if (!doc->Get(it.key(), now)) throw std::runtime_error("nothing at " + it.key() + " (set_state_values changes what is there; dump_state shows it)");
        if (now.is_number() != it.value().is_number() && !now.is_string())
            throw std::runtime_error(it.key() + " holds " + now.dump().substr(0, 80) + ", not a value of that type");
        if (!doc->Set(it.key(), it.value())) throw std::runtime_error("could not set " + it.key());
    }
    std::vector<uint8_t> before;
    if (!p.m_hosted->SaveState(before)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    const std::string container = doc->Container();
    LoadAndCheck(e, doc->Encode(), reply, [container, values, before](Entry& e, const std::vector<uint8_t>& state, bool last) -> json {
        std::string error;
        std::unique_ptr<PatchDoc> after = DecodePatch(container, state, error);
        json result = json::object(), lost = json::array();
        for (auto it = values.begin(); it != values.end(); ++it)
        {
            json now;
            if (!after || !after->Get(it.key(), now) || !ValuesMatch(now, it.value())) lost.push_back({{"path", it.key()}, {"now", now}});
            result[it.key()] = now;
        }
        if (lost.empty()) return {{"instance", e.id}, {"now", result}};
        if (!last) return nullptr;
        e.plugin->m_hosted->LoadState(before);
        throw std::runtime_error(e.plugin->m_hosted->Desc().name + " did not keep " + lost.dump().substr(0, 600) + "; its state is back as it was");
    });
}

json McpHub::ExportState(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    const std::string what = ArgString(args, "what").empty() ? "own" : ArgString(args, "what");
    std::vector<uint8_t> data;
    if (what == "own" ? !p.m_hosted->SaveOwnState(data) : what == "plugin" ? !p.m_hosted->SaveState(data) : true)
        throw std::runtime_error(what == "own" || what == "plugin" ? p.m_hosted->Desc().name + " did not save its state" : "\"what\" is own or plugin");
    std::string container = "binary", error;
    if (what == "own")
        if (auto doc = DecodePatch("", data, error))
        {
            container = doc->Container();
            // the XML as text; import_state puts the JUCE block header (or Surge XT's header and
            // wavetables) back
            if (container == "juce-xml" || container == "surge")
            {
                const std::string xml = doc->Dump("", std::string::npos, 0);
                data.assign(xml.begin(), xml.end());
            }
            // u-he: the .h2p text without the length header; bytes that are not UTF-8 stay base64
            else if (std::string h2p; container == "u-he" && UheStateText(data, h2p))
            {
                if (IsUtf8(h2p)) data.assign(h2p.begin(), h2p.end());
                else container = "binary";
            }
        }
    const bool text = container != "binary";
    const char* wrapNote = container == "juce-xml" ? "the XML of the synth's JUCE state block; import_state wraps it again"
                           : container == "surge"  ? "the patch XML of Surge XT's state; import_state puts its header and the current wavetables back"
                           : container == "u-he"   ? "the synth's .h2p patch text; import_state puts the length header back where the synth has one"
                                                   : nullptr;
    if (ArgFlag(args, "inline"))
    {
        // in the reply itself, for clients that cannot read Chameleon's folder
        if (data.size() > (8u << 20)) throw std::runtime_error("the state is " + std::to_string(data.size() >> 20) + " MB, over 8 MB: export it to a file");
        json r = {{"instance", e.id}, {"bytes", data.size()}, {"what", what}, {"container", container}};
        if (text) r["text"] = std::string(data.begin(), data.end());
        else r["base64"] = mcp::Base64Of(data);
        if (wrapNote) r["note"] = wrapNote;
        return r;
    }
    std::string name = ArgString(args, "file");
    if (name.empty())
    {
        std::string synth;
        for (const char c : p.m_hosted->Desc().name)
            synth += std::isalnum(static_cast<unsigned char>(c)) ? c : '-';
        const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        char stamp[32];
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&now));
        name = synth + "-" + stamp + (what == "plugin" ? "-plugin" : "") +
               (container == "json" ? ".json" : container == "u-he" ? ".h2p" : text ? ".xml" : ".bin");
    }
    const auto path = ExchangeFile(name);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    if (!out) throw std::runtime_error("could not write " + path.u8string());
    json r = {{"instance", e.id}, {"file", path.u8string()}, {"bytes", data.size()}, {"what", what}, {"container", container}};
    if (wrapNote) r["note"] = wrapNote;
    return r;
}

void McpHub::ImportState(Entry& e, const json& args, Reply reply)
{
    ChameleonPlugin& p = *e.plugin;
    const std::string what = ArgString(args, "what").empty() ? "own" : ArgString(args, "what");
    if (what != "own" && what != "plugin") throw std::runtime_error("\"what\" is own or plugin");
    // the state from a file in the exchange folder, or in the call itself (text or base64) for
    // clients that cannot write there
    const bool hasText = args.contains("text") && args["text"].is_string(), hasBase64 = args.contains("base64") && args["base64"].is_string();
    const std::string fileArg = ArgString(args, "file");
    if (int(!fileArg.empty()) + int(hasText) + int(hasBase64) != 1) throw std::runtime_error("give one of file, text or base64");
    std::vector<uint8_t> data;
    std::filesystem::path path;
    std::string label = "the state given";
    if (hasText)
    {
        const std::string& t = args["text"].get_ref<const std::string&>();
        data.assign(t.begin(), t.end());
    }
    else if (hasBase64)
    {
        if (!DecodeBase64(args["base64"].get<std::string>(), data)) throw std::runtime_error("\"base64\" is not base64");
    }
    else
    {
        path = ExchangeFile(fileArg);
        label = path.filename().u8string();
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec) throw std::runtime_error("no file " + path.u8string());
        if (size > (64u << 20)) throw std::runtime_error("the file is over 64 MB");
        std::ifstream in(path, std::ios::binary);
        data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (data.empty() || data.size() > (64u << 20)) throw std::runtime_error(label + " is empty or over 64 MB");
    std::vector<uint8_t> before, check, probe;
    if (!p.m_hosted->SaveState(before)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    std::string error;
    // A synth given another synth's state may hang (Vital on XML did): the file has to look like
    // the state the synth has now, the same container, or binary starting with the same 4 bytes.
    if (what == "own" && p.m_hosted->SaveOwnState(probe) && !ArgFlag(args, "force"))
    {
        auto kindOf = [](const std::vector<uint8_t>& d) {
            std::string ignored;
            if (DecodePatch("json", d, ignored)) return std::string("JSON");
            if (DecodePatch("juce-xml", d, ignored) || DecodePatch("surge", d, ignored)) return std::string("XML");
            if (DecodePatch("u-he", d, ignored)) return std::string("a u-he patch");
            return std::string("binary");
        };
        const std::string now = kindOf(probe), file = kindOf(data);
        const bool sameStart = data.size() >= 4 && probe.size() >= 4 && std::memcmp(data.data(), probe.data(), 4) == 0;
        if (now != file || (now == "binary" && !sameStart))
            throw std::runtime_error(label + " is " + file + (now == file ? " that starts differently from " : ", but ") + p.m_hosted->Desc().name +
                                     "'s state is " + now + ": it may be another synth's. Give force: true if it is right; take a snapshot first");
    }
    // XML text gets the wrapping the synth expects: the JUCE block header, or Surge XT's header
    // and the wavetables of its current state
    std::vector<uint8_t> own;
    size_t lead = 0;
    while (lead < data.size() && (data[lead] == ' ' || data[lead] == '\n' || data[lead] == '\r' || data[lead] == '\t')) ++lead;
    const bool xmlText = lead < data.size() && data[lead] == '<';
    if (what == "own" && xmlText)
    {
        data.erase(data.begin(), data.begin() + long(lead));
        while (!data.empty() && (data.back() == 0 || data.back() == '\n' || data.back() == '\r' || data.back() == ' ')) data.pop_back();
        if (probe.size() > 8 && std::memcmp(probe.data(), "VC2!", 4) == 0)
        {
            const uint32_t len = uint32_t(data.size() + 1);
            own = {'V', 'C', '2', '!', uint8_t(len), uint8_t(len >> 8), uint8_t(len >> 16), uint8_t(len >> 24)};
            own.insert(own.end(), data.begin(), data.end());
            own.push_back(0);
        }
        else if (std::string ignored; DecodePatch("surge", probe, ignored))
        {
            const uint32_t old = uint32_t(probe[4]) | uint32_t(probe[5]) << 8 | uint32_t(probe[6]) << 16 | uint32_t(probe[7]) << 24;
            const uint32_t len = uint32_t(data.size());
            own.assign(probe.begin(), probe.begin() + 32);
            for (int i = 0; i < 4; ++i) own[size_t(4 + i)] = uint8_t(len >> (8 * i));
            own.insert(own.end(), data.begin(), data.end());
            own.insert(own.end(), probe.begin() + 32 + long(old), probe.end());
        }
    }
    // u-he .h2p text (export_state's, or a preset file) gets the length header back where the synth has one
    if (std::string h2p; what == "own" && own.empty() && !xmlText && UheStateText(data, h2p)) UheStateLike(probe, h2p, own);
    if (own.empty()) own = data;
    json r = {{"instance", e.id}, {"bytes", data.size()}, {"what", what}, {"note", "the synth took it; render or describe_patch to check what it made of it"}};
    if (!path.empty()) r["file"] = path.u8string();
    if (what == "plugin")
    {
        if (const std::string wrong = CheckStateTypes(before, data); !wrong.empty() && !ArgFlag(args, "force"))
            throw std::runtime_error(wrong + ". " + p.m_hosted->Desc().name + " did not get it; its state is unchanged");
        p.m_hosted->NameNext((path.empty() ? SoundName(data, p.m_preset.title) : label) + " (from an AI assistant)");
        const bool took = p.m_hosted->LoadState(data);
        const std::string said = p.m_hosted->LoadMessage();
        if (!took || !said.empty() || !p.m_hosted->SaveOwnState(check))
        {
            p.m_hosted->LoadState(before);
            throw std::runtime_error(p.m_hosted->Desc().name + " did not take " + label + (said.empty() ? "" : " (it showed the user: \"" + said + "\")") +
                                     "; its state is back as it was");
        }
        e.touched.clear();
        p.m_hostedParamsChanged.fetch_or(1);
        p.MarkDirty();
        r["state_now_bytes"] = check.size();
        return reply(Ok(r));
    }
    // a synth that takes a state on its next audio block still gives the old one back at first
    std::vector<uint8_t> old;
    p.m_hosted->SaveOwnState(old);
    LoadAndCheck(e, own, reply, [r, old, own, before, label](Entry& e, const std::vector<uint8_t>& now, bool last) -> json {
        if (!now.empty() && (now != old || own == old || last))
        {
            json out = r;
            out["state_now_bytes"] = now.size();
            return out;
        }
        if (!last) return nullptr;
        e.plugin->m_hosted->LoadState(before);
        throw std::runtime_error(e.plugin->m_hosted->Desc().name + " did not take " + label + "; its state is back as it was");
    }, path.empty() ? std::string() : label, !ArgFlag(args, "force"));
}

// ---------------------------------------------------------------------------- render

namespace
{

std::filesystem::path RendersFolder()
{
    const auto dir = std::filesystem::u8path(CloudSession::DataFolder()) / "mcp" / "renders";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

constexpr size_t kKeepRenders = 64;

bool ValidRenderId(const std::string& id)
{
    return id.size() >= 2 && id.size() <= 24 && id[0] == 'r' && std::all_of(id.begin() + 1, id.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string RenderUri(const std::string& id) { return "chameleon://renders/" + id + ".wav"; }

/// The newest renders on disk stay; older files go (they outlive the process for the resources).
void PruneRenders()
{
    std::error_code ec;
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    for (const auto& f : std::filesystem::directory_iterator(RendersFolder(), ec))
        if (f.path().extension() == ".wav") files.emplace_back(f.last_write_time(ec), f.path());
    if (files.size() < kKeepRenders) return;
    std::sort(files.begin(), files.end());
    for (size_t i = 0; i + kKeepRenders <= files.size(); ++i) std::filesystem::remove(files[i].second, ec);
}

/// A WAV file (32-bit float or 16-bit PCM) as two float channels (mono doubled).
bool ReadWav(const std::filesystem::path& path, std::vector<float>& l, std::vector<float>& r, int& rate)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    const std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (b.size() < 44 || std::memcmp(b.data(), "RIFF", 4) != 0 || std::memcmp(b.data() + 8, "WAVE", 4) != 0) return false;
    auto u16 = [&](size_t at) { return uint32_t(b[at]) | uint32_t(b[at + 1]) << 8; };
    auto u32 = [&](size_t at) { return u16(at) | u16(at + 2) << 16; };
    int format = 0, channels = 0, bits = 0;
    for (size_t at = 12; at + 8 <= b.size();)
    {
        const uint32_t size = u32(at + 4);
        if (std::memcmp(b.data() + at, "fmt ", 4) == 0 && size >= 16 && at + 24 <= b.size())
        {
            format = int(u16(at + 8));
            channels = int(u16(at + 10));
            rate = int(u32(at + 12));
            bits = int(u16(at + 22));
        }
        else if (std::memcmp(b.data() + at, "data", 4) == 0 && channels > 0)
        {
            if (!((format == 3 && bits == 32) || (format == 1 && bits == 16))) return false;
            const size_t bytes = std::min<size_t>(size, b.size() - at - 8);
            const size_t width = size_t(bits / 8), frames = bytes / (width * size_t(channels));
            l.resize(frames);
            r.resize(frames);
            for (size_t i = 0; i < frames; ++i)
                for (int c = 0; c < 2; ++c)
                {
                    const size_t off = at + 8 + (i * size_t(channels) + size_t(std::min(c, channels - 1))) * width;
                    float v = 0;
                    if (format == 3)
                    {
                        const uint32_t x = u32(off);
                        std::memcpy(&v, &x, 4);
                    }
                    else
                        v = float(int16_t(uint16_t(u16(off)))) / 32768.0f;
                    (c == 0 ? l : r)[i] = v;
                }
            return true;
        }
        at += 8 + size + (size & 1);
    }
    return false;
}

std::vector<uint8_t> WavPcm16(const std::vector<float>& l, const std::vector<float>* r, int rate)
{
    const int channels = r ? 2 : 1;
    const uint32_t data = uint32_t(l.size() * size_t(channels) * 2);
    std::vector<uint8_t> out;
    out.reserve(44 + data);
    auto put = [&](uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(uint8_t(v >> (8 * i)));
    };
    out.insert(out.end(), {'R', 'I', 'F', 'F'});
    put(36 + data, 4);
    out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put(16, 4);
    put(1, 2);
    put(uint32_t(channels), 2);
    put(uint32_t(rate), 4);
    put(uint32_t(rate * channels * 2), 4);
    put(uint32_t(channels * 2), 2);
    put(16, 2);
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    put(data, 4);
    for (size_t i = 0; i < l.size(); ++i)
        for (int c = 0; c < channels; ++c)
        {
            const float v = std::clamp(c == 0 ? l[i] : (*r)[i], -1.0f, 1.0f);
            put(uint32_t(uint16_t(int16_t(std::lround(v * 32767.0f)))), 2);
        }
    return out;
}

double Db(double v) { return v > 1e-12 ? 20 * std::log10(v) : -240.0; }

/// In-place radix-2 FFT (n a power of two).
void Fft(std::vector<std::complex<double>>& x)
{
    const size_t n = x.size();
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double a = -2 * 3.14159265358979323846 / double(len);
        const std::complex<double> w(std::cos(a), std::sin(a));
        for (size_t i = 0; i < n; i += len)
        {
            std::complex<double> wk(1, 0);
            for (size_t k = 0; k < len / 2; ++k)
            {
                const auto u = x[i + k], v = x[i + k + len / 2] * wk;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                wk *= w;
            }
        }
    }
}

/// Magnitude spectra of the mono mix, 2048-point Hann frames every 1024 samples.
std::vector<std::vector<double>> Stft(const std::vector<float>& l, const std::vector<float>& r, size_t frames)
{
    constexpr size_t n = 2048, hop = 1024;
    std::vector<std::vector<double>> out;
    std::vector<std::complex<double>> buf(n);
    for (size_t at = 0; at + n <= frames; at += hop)
    {
        for (size_t i = 0; i < n; ++i)
        {
            const double w = 0.5 - 0.5 * std::cos(2 * 3.14159265358979323846 * double(i) / double(n));
            buf[i] = {w * 0.5 * (double(l[at + i]) + double(r[at + i])), 0.0};
        }
        Fft(buf);
        std::vector<double> mag(n / 2);
        for (size_t k = 0; k < n / 2; ++k) mag[k] = std::abs(buf[k]);
        out.push_back(std::move(mag));
    }
    return out;
}
double Round1(double v) { return std::round(v * 10) / 10; }

/// How b differs from a: in the samples (the difference's level against a, correlation), and in
/// the analysis numbers both have.
json CompareSound(const std::vector<float>& al, const std::vector<float>& ar, const std::vector<float>& bl, const std::vector<float>& br,
                  const json& aa, const json& ba, int rate = kRate)
{
    const size_t n = std::min(al.size(), bl.size());
    double ea = 0, eb = 0, ed = 0, cross = 0, maxDiff = 0;
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 2; ++c)
        {
            const double x = c == 0 ? al[i] : ar[i], y = c == 0 ? bl[i] : br[i];
            ea += x * x;
            eb += y * y;
            ed += (x - y) * (x - y);
            cross += x * y;
            maxDiff = std::max(maxDiff, std::fabs(x - y));
        }
    const double diffDb = Db(std::sqrt(ed / std::max(ea, 1e-24)));
    // the magnitude spectra over time: blind to phase, so a free-running oscillator phase does not count
    const auto sa = Stft(al, ar, n), sb = Stft(bl, br, n);
    double sref = 0, sdiff = 0;
    for (size_t f = 0; f < sa.size(); ++f)
        for (size_t k = 0; k < sa[f].size(); ++k)
        {
            sref += sa[f][k] * sa[f][k];
            sdiff += (sa[f][k] - sb[f][k]) * (sa[f][k] - sb[f][k]);
        }
    const double specDb = sa.empty() ? diffDb : Db(std::sqrt(sdiff / std::max(sref, 1e-24)));
    json out = {{"frames_compared", n},
                {"length_difference_s", (double(bl.size()) - double(al.size())) / rate},
                {"identical", maxDiff == 0.0},
                {"max_sample_difference", maxDiff},
                {"difference_db_vs_reference", Round1(diffDb)},
                {"spectral_difference_db", Round1(specDb)},
                {"level_change_db", Round1(Db(std::sqrt(eb)) - Db(std::sqrt(ea)))},
                {"correlation", ea > 0 && eb > 0 ? std::round(cross / std::sqrt(ea * eb) * 1000) / 1000 : 0.0}};
    out["reading"] = maxDiff == 0.0  ? "the same samples"
                     : diffDb < -60  ? "practically the same (the difference is over 60 dB down)"
                     : specDb < -25  ? "the same spectrum over time; the waveforms differ (oscillator phase, free-running modulation)"
                     : specDb < -12  ? "close: a small change in level or timbre"
                     : specDb < -4   ? "clearly different"
                                     : "a very different sound";
    out["how_to_read"] = "difference_db compares samples (phase counts); spectral_difference_db compares magnitude spectra over time "
                         "(phase does not). Below -25 dB the spectra match; two renders of one patch show the synth's own variation.";
    json deltas = json::object();
    const std::vector<std::pair<const char*, const char*>> keys = {
        {"level", "rms_dbfs"}, {"level", "peak_dbfs"}, {"spectrum", "centroid_hz"}, {"spectrum", "rolloff85_hz"}, {"spectrum", "flatness"},
        {"envelope", "attack_ms"}, {"envelope", "decay_ms"}, {"envelope", "sustain_db"}, {"envelope", "release_ms"}, {"stereo", "correlation"}};
    for (const auto& [group, key] : keys)
        if (aa.contains(group) && ba.contains(group) && aa[group].is_object() && ba[group].is_object() && aa[group].contains(key) &&
            ba[group].contains(key) && aa[group][key].is_number() && ba[group][key].is_number())
            deltas[std::string(group) + "." + key] = {{"reference", aa[group][key]}, {"this", ba[group][key]}};
    if (!deltas.empty()) out["analysis"] = deltas;
    return out;
}

} // namespace

/// MCP resources: the renders on disk. Runs on the server's threads: files only.
json RenderResources(const std::string& method, const json& params)
{
    const auto dir = RendersFolder();
    std::error_code ec;
    if (method == "resources/list")
    {
        std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
        for (const auto& f : std::filesystem::directory_iterator(dir, ec))
            if (f.path().extension() == ".wav" && ValidRenderId(f.path().stem().u8string())) files.emplace_back(f.last_write_time(ec), f.path());
        std::sort(files.rbegin(), files.rend());
        json list = json::array();
        for (const auto& [time, path] : files)
            list.push_back({{"uri", RenderUri(path.stem().u8string())},
                            {"name", path.stem().u8string() + ".wav"},
                            {"title", "Chameleon render " + path.stem().u8string()},
                            {"mimeType", "audio/wav"},
                            {"size", std::filesystem::file_size(path, ec)}});
        return {{"resources", list}};
    }
    const std::string uri = params.value("uri", "");
    const std::string prefix = "chameleon://renders/";
    if (uri.rfind(prefix, 0) != 0 || uri.size() < prefix.size() + 6 || uri.compare(uri.size() - 4, 4, ".wav") != 0)
        throw std::runtime_error("no resource " + uri);
    const std::string id = uri.substr(prefix.size(), uri.size() - prefix.size() - 4);
    if (!ValidRenderId(id)) throw std::runtime_error("no resource " + uri);
    std::ifstream in(dir / (id + ".wav"), std::ios::binary);
    if (!in) throw std::runtime_error("render " + id + " is gone (the newest 64 are kept)");
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return {{"contents", json::array({{{"uri", uri}, {"mimeType", "audio/wav"}, {"blob", mcp::Base64Of(data)}}})}};
}

void McpHub::RenderArgs(const json& args, RenderJob& job, bool batch)
{
    std::vector<host::Note>& notes = job.notes;
    const std::string phrase = ArgString(args, "phrase");
    double tailDefault = 2.0;
    if (args.contains("notes") && !args["notes"].is_null())
    {
        if (!args["notes"].is_array() || args["notes"].empty()) throw std::runtime_error("\"notes\" is a list of notes");
        if (args["notes"].size() > kMaxNotes) throw std::runtime_error("at most 128 notes");
        for (const auto& n : args["notes"])
        {
            host::Note note;
            note.length = 1.0;
            if (n.is_object())
            {
                if (!n.contains("note")) throw std::runtime_error("each note needs \"note\"");
                note.note = NoteArg(n["note"]);
                note.start = std::max(0.0, ArgDouble(n, "start", 0.0));
                note.length = std::max(0.01, ArgDouble(n, "length", 1.0));
                note.velocity = std::clamp(ArgInt(n, "velocity", 100), 1, 127);
            }
            else
                note.note = NoteArg(n);
            notes.push_back(note);
        }
    }
    else if (!phrase.empty())
    {
        // the phrases as sample.cloud plays them for its previews (GET /v1/phrases), else Chameleon's own
        const PhraseBook book = CurrentPhrases();
        if (!KnowsPhrase(book, phrase))
        {
            std::string names;
            for (const auto& n : PhraseNames(book)) names += (names.empty() ? "" : ", ") + n;
            throw std::runtime_error("\"phrase\" is one of: " + names);
        }
        int root = 48;
        if (args.contains("root")) root = NoteArg(args["root"]);
        notes = NotesOf(book, phrase, root);
        tailDefault = book.tailMax;
    }
    else
        notes.push_back({0.0, 1.5, 48, 100});
    double end = 0;
    for (const auto& n : notes) end = std::max(end, n.start + n.length);
    if (end > kMaxNotesEnd) throw std::runtime_error("the notes must end within 20 s");
    job.tail = std::clamp(ArgDouble(args, "tail_max_s", tailDefault), 0.0, kMaxTail);
    job.spectrogram = job.spectrum = !batch;
    if (args.contains("images") && args["images"].is_array())
    {
        job.spectrogram = job.spectrum = false;
        for (const auto& i : args["images"])
        {
            job.spectrogram |= i == "spectrogram";
            job.spectrum |= i == "spectrum";
        }
    }
}

void McpHub::PrepareRender(Entry& e, const json& v, RenderJob& job)
{
    ChameleonPlugin& p = *e.plugin;
    if (!ArgString(v, "label").empty()) job.label = ArgString(v, "label");
    // the state it starts from
    const std::string snapshot = ArgString(v, "snapshot");
    if (!snapshot.empty())
    {
        const auto it = e.snapshots.find(snapshot);
        if (it == e.snapshots.end()) throw std::runtime_error("no snapshot \"" + snapshot + "\"");
        job.state = it->second;
        job.applied["snapshot"] = snapshot;
    }
    else if (!p.m_hosted->SaveState(job.state))
        throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state for the render");

    std::vector<SynthProfile> profiles = LoadProfiles(ProfilesFolder());
    const SynthProfile* profile = MatchProfile(profiles, p.m_hosted->Desc());
    auto needProfile = [&](const char* what) {
        if (!profile) throw std::runtime_error(std::string(what) + " needs Chameleon's profile of " + p.m_hosted->Desc().name + ", and there is none");
    };
    if (profile) job.container = profile->j.value("container", "");
    bool wholePatch = !snapshot.empty();

    // assets for this render only: a preset, a wavetable
    json assets = v.contains("assets") && v["assets"].is_array() ? v["assets"] : json::array();
    if (!ArgString(v, "preset").empty()) assets.push_back({{"kind", "presets"}, {"slot", "patch"}, {"library_id", ArgString(v, "preset")}});
    for (const auto& a : assets)
    {
        needProfile("an asset");
        const std::string kind = ArgString(a, "kind");
        std::string path, slotName, error;
        if (!AssetSlotPath(*profile, kind, ArgString(a, "slot"), path, slotName, error)) throw std::runtime_error(error);
        json asset;
        if (a.contains("generate") ? !GenerateAsset(*profile, kind, a["generate"], asset, error)
                                   : !LoadLibraryAsset(*profile, kind, ArgString(a, "library_id"), asset, error))
            throw std::runtime_error(error);
        if (profile->j["assets"][kind].value("whole_patch", false)) wholePatch = true;
        json shown = {{"kind", kind}, {"slot", slotName}, {"asset", AssetSummary(*profile, kind, asset)}};
        if (!ArgString(a, "library_id").empty()) shown["library_id"] = ArgString(a, "library_id");
        job.applied["assets"].push_back(shown);
        job.edits.emplace_back(path, std::move(asset));
    }
    if (v.contains("bypass") && !v["bypass"].is_null())
    {
        needProfile("bypass");
        if (!v["bypass"].is_array()) throw std::runtime_error("\"bypass\" is a list of group names");
        for (const auto& g : v["bypass"])
        {
            std::string error = "a bypass group is a name";
            if (!g.is_string() || !BypassValues(*profile, g.get<std::string>(), job.edits, error)) throw std::runtime_error(error);
        }
        job.applied["bypass"] = v["bypass"];
    }
    if (v.contains("state_values") && !v["state_values"].is_null())
    {
        if (!v["state_values"].is_object()) throw std::runtime_error("\"state_values\" is an object: path -> value");
        for (auto it = v["state_values"].begin(); it != v["state_values"].end(); ++it) job.edits.emplace_back(it.key(), it.value());
        job.applied["state_values"] = v["state_values"];
    }

    // parameters: the model's live values (on the live sound only), then this render's own
    if (!wholePatch && e.touchedFor == p.m_hosted.get() && e.touchedPreset == p.m_preset.path)
        for (uint32_t id : e.touched)
        {
            double value = 0.0;
            if (p.m_hosted->GetParamValue(id, value)) job.overrides.push_back({0, id, value});
        }
    if (v.contains("overrides") && !v["overrides"].is_null())
    {
        if (!v["overrides"].is_array()) throw std::runtime_error("\"overrides\" is a list of {\"id\" or \"name\", \"value\" or \"text\"}");
        json shown = json::array();
        for (const auto& c : v["overrides"])
        {
            const host::ParamInfo* info = nullptr;
            if (c.contains("id") && c["id"].is_number_integer())
            {
                for (const auto& pi : p.m_params)
                    if (pi.id == c["id"].get<uint32_t>()) info = &pi;
            }
            else if (c.contains("name") && c["name"].is_string())
                for (const auto& pi : p.m_params)
                    if (Lower(pi.name) == Lower(c["name"].get<std::string>()))
                    {
                        if (info) throw std::runtime_error("several parameters are named \"" + pi.name + "\": use the id");
                        info = &pi;
                    }
            if (!info) throw std::runtime_error("an override names no parameter: " + c.dump() + " (list_parameters finds them)");
            double value = 0.0;
            if (c.contains("text") && c["text"].is_string())
            {
                if (!ValueForText(*p.m_hosted, *info, c["text"].get<std::string>(), value))
                    throw std::runtime_error(info->name + " does not take the text \"" + c["text"].get<std::string>() + "\"");
                value = Snap(*info, value);
            }
            else if (c.contains("value") && c["value"].is_number())
                value = Snap(*info, c["value"].get<double>());
            else
                throw std::runtime_error("each override needs \"value\" or \"text\"");
            job.overrides.push_back({0, info->id, value});
            shown.push_back({{"id", info->id}, {"name", info->name}, {"value", value}});
        }
        job.applied["overrides"] = shown;
    }
    job.fresh = ArgFlag(v, "fresh_instance");
    if (job.fresh) job.applied["fresh_instance"] = true;
    job.compareId = ArgString(v, "compare_to");
    if (!job.compareId.empty() && job.compareId[0] != '#')
    {
        const RenderRecord* rec = FindRender(job.compareId);
        if (!rec) throw std::runtime_error("no render " + job.compareId + " to compare to (this session's newest 64)");
        job.comparePath = rec->path;
        job.compareAnalysis = rec->analysis;
    }
}

const McpHub::RenderRecord* McpHub::FindRender(const std::string& id) const
{
    for (const auto& r : m_renders)
        if (r.id == id) return &r;
    return nullptr;
}

void McpHub::Render(Entry& e, const json& args, Reply reply)
{
    RenderJob job;
    RenderArgs(args, job, false);
    PrepareRender(e, args, job);
    std::vector<RenderJob> jobs;
    jobs.push_back(std::move(job));
    RunRenders(e, std::move(jobs), false, reply);
}

void McpHub::RenderBatch(Entry& e, const json& args, Reply reply)
{
    if (!args.contains("items") || !args["items"].is_array() || args["items"].empty() || args["items"].size() > 16)
        throw std::runtime_error("\"items\" is a list of 1 to 16 variations");
    RenderJob common;
    RenderArgs(args, common, true);
    double length = 0;
    for (const auto& n : common.notes) length = std::max(length, n.start + n.length);
    if ((length + common.tail) * double(args["items"].size()) > 160)
        throw std::runtime_error("too much to render in one call: fewer items or shorter notes (about 160 s of sound at most)");
    const int baseline = args.contains("baseline") && args["baseline"].is_number_integer() ? args["baseline"].get<int>() : -1;
    if (baseline >= int(args["items"].size())) throw std::runtime_error("\"baseline\" is the index of an item");
    std::vector<RenderJob> jobs;
    int i = 0;
    for (const auto& item : args["items"])
    {
        if (!item.is_object()) throw std::runtime_error("each item is an object (an empty one renders the current sound)");
        RenderJob job = common;
        try
        {
            PrepareRender(e, item, job);
        }
        catch (const std::exception& ex)
        {
            throw std::runtime_error("item " + std::to_string(i) + ": " + ex.what());
        }
        if (job.label.empty()) job.label = "item " + std::to_string(i);
        job.batchIndex = i;
        if (job.compareId.empty() && baseline >= 0 && baseline != i) job.compareId = "#" + std::to_string(baseline);
        jobs.push_back(std::move(job));
        ++i;
    }
    // the baseline goes first so that the others can compare to it
    if (baseline > 0) std::rotate(jobs.begin(), jobs.begin() + baseline, jobs.begin() + baseline + 1);
    RunRenders(e, std::move(jobs), true, reply);
}

void McpHub::RunRenders(Entry& e, std::vector<RenderJob> jobs, bool batch, Reply reply)
{
    auto shared = std::make_shared<std::vector<RenderJob>>(std::move(jobs));
    // the model's latest values first reach the live synth; then a second instance renders
    AfterApplied(e, reply, [this, id = e.id, shared, batch](bool, Reply reply) {
        Entry* e = ById(id);
        if (!e || !e->plugin->m_hosted) return reply(mcp::ToolError("the synth went away"));
        Op op;
        op.instance = id;
        op.deadline = Clock::now() + std::chrono::seconds(110);
        op.reply = reply;
        size_t next = 0;
        bool running = false;
        json results = json::array(), images = json::array();
        std::map<std::string, std::string> byLabel; // batch item index ("#k") -> its render id
        op.step = [this, id, shared, batch, next, running, results, images, byLabel, reply](bool timedOut) mutable {
            std::vector<RenderJob>& jobs = *shared;
            Entry* e = ById(id);
            if (!e) return true;
            auto finish = [&] {
                json content = json::array({mcp::TextContent(json{{"instance", id}, {"renders", results}}.dump(-1, ' ', false, json::error_handler_t::replace))});
                for (auto& i : images) content.push_back(std::move(i));
                reply({{"content", content}, {"isError", false}});
            };
            if (!running)
            {
                if (timedOut)
                {
                    if (batch && next > 0)
                    {
                        results.push_back({{"error", "out of time: the items from here on were not rendered"}});
                        finish();
                    }
                    else
                        reply(mcp::ToolError("another render of this instance took too long"));
                    return true;
                }
                if (e->renderer && e->renderer->busy) return false; // the one before is still going
                RenderJob& job = jobs[next];
                if (!job.compareId.empty() && job.compareId[0] == '#') // the batch's baseline
                {
                    const auto found = byLabel.find(job.compareId);
                    const RenderRecord* rec = found == byLabel.end() ? nullptr : FindRender(found->second);
                    job.compareId = rec ? rec->id : std::string();
                    if (rec)
                    {
                        job.comparePath = rec->path;
                        job.compareAnalysis = rec->analysis;
                    }
                }
                std::string error;
                if (!StartRender(*e, job, error))
                {
                    if (!batch)
                    {
                        reply(mcp::ToolError(error));
                        return true;
                    }
                    results.push_back({{"label", job.label}, {"error", error}});
                    if (++next == jobs.size())
                    {
                        finish();
                        return true;
                    }
                    return false;
                }
                running = true;
                return false;
            }
            Renderer& r = *e->renderer;
            if (!r.finished)
            {
                if (timedOut)
                {
                    r.cancel = true;
                    if (r.thread.joinable()) r.thread.join();
                    r.busy = false;
                    if (batch && next > 0)
                    {
                        results.push_back({{"label", jobs[next].label}, {"error", "out of time: this item and the ones after were not rendered"}});
                        finish();
                    }
                    else
                        reply(mcp::ToolError("the render took too long"));
                    return true;
                }
                r.plugin->Idle();
                return false;
            }
            if (r.thread.joinable()) r.thread.join();
            r.busy = false;
            running = false;
            const RenderJob& job = jobs[next];
            if (r.info.is_null())
            {
                reply(mcp::ToolError("the render was cancelled"));
                return true;
            }
            m_renders.push_back({r.id, job.label, r.info.value("wav", ""), r.info.value("synth", ""), r.info.value("analysis", json::object())});
            if (m_renders.size() > kKeepRenders) m_renders.erase(m_renders.begin());
            if (!batch)
            {
                json content = json::array({mcp::TextContent(r.info.dump(-1, ' ', false, json::error_handler_t::replace))});
                for (auto& i : r.images) content.push_back(std::move(i));
                reply({{"content", content}, {"isError", false}});
                return true;
            }
            byLabel["#" + std::to_string(job.batchIndex)] = r.id;
            results.push_back(std::move(r.info));
            if (!r.images.empty())
            {
                images.push_back(mcp::TextContent("Pictures of " + job.label + " (" + r.id + "):"));
                for (auto& i : r.images) images.push_back(std::move(i));
            }
            r.info = {};
            r.images = json::array();
            if (++next < jobs.size()) return false;
            finish();
            return true;
        };
        m_ops.push_back(std::move(op));
    });
}

bool McpHub::StartRender(Entry& e, RenderJob& job, std::string& error)
{
    ChameleonPlugin& p = *e.plugin;
    const host::PluginDesc desc = p.m_hosted->Desc();
    if (!e.renderer) e.renderer = std::make_unique<Renderer>();
    Renderer& r = *e.renderer;
    if (r.thread.joinable()) r.thread.join();
    if (r.plugin && (r.key != PluginKey(desc) || job.fresh))
    {
        if (r.plugin->IsActive()) r.plugin->Deactivate();
        r.plugin.reset();
    }
    if (!r.plugin)
    {
        r.plugin = host::LoadPlugin(desc, error);
        if (!r.plugin)
        {
            error = "a second instance of " + desc.name + " would not load: " + error;
            return false;
        }
        r.key = PluginKey(desc);
    }
    else if (r.plugin->IsActive())
        r.plugin->Deactivate(); // a clean start: no voices or effect tails of the last render
    // at the DAW's rate: some synths keep the rate in globals all their instances share (FB-3300,
    // Dexed), so a second instance at another rate detunes the one the user hears
    r.rate = p.m_active && p.m_sampleRate >= 8000.0 ? int(std::lround(p.m_sampleRate)) : kRate;
    if (!r.plugin->Activate(r.rate, 1, kBlock))
    {
        r.plugin.reset();
        error = "a second instance of " + desc.name + " would not start";
        return false;
    }
    r.plugin->NameNext(p.m_preset.title.empty() ? std::string("a sound rendered for an AI assistant") : p.m_preset.title + " (rendered for an AI assistant)");
    if (!r.plugin->LoadState(job.state))
    {
        error = "a second instance of " + desc.name + " did not take the state";
        return false;
    }
    if (!job.edits.empty()) // this render's own changes to the state
    {
        std::vector<uint8_t> own;
        std::unique_ptr<PatchDoc> doc;
        if (r.plugin->SaveOwnState(own)) doc = DecodePatch(job.container, own, error);
        if (!doc)
        {
            error = "the render's changes need the state decoded: " + error;
            return false;
        }
        for (const auto& [path, value] : job.edits)
            if (!doc->Set(path, value))
            {
                error = "the state has nothing at " + (path.empty() ? std::string("/") : path);
                return false;
            }
        const std::vector<uint8_t> changed = doc->Encode();
        if (error = CheckStateTypes(own, changed); !error.empty()) return false;
        r.plugin->NameNext(SoundName(changed, p.m_preset.title) + " (rendered for an AI assistant)");
        if (!r.plugin->LoadOwnState(changed))
        {
            error = "the render instance did not take the changed state";
            return false;
        }
        if (!r.plugin->LoadMessage().empty())
        {
            error = desc.name + " showed the user an error about the render's changes: \"" + r.plugin->LoadMessage() + "\"";
            return false;
        }
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    r.id = "r" + std::to_string(ms % 100000000000LL) + std::to_string(++m_renderCount % 10);
    PruneRenders();
    const std::string wavPath = (RendersFolder() / (r.id + ".wav")).u8string();
    r.busy = true;
    r.finished = false;
    r.cancel = false;
    r.info = {};
    r.images = json::array();
    r.thread = std::thread([&r, job, wavPath, id = e.id, synth = desc.name] {
        host::HostedPlugin& plugin = *r.plugin;
        plugin.StartProcessing();
        // the state settles in a few silent blocks (some synths apply it on another thread); the
        // parameter values go in at the start and again at the end of them
        std::vector<float> l(kBlock), rr(kBlock);
        for (int i = 0; i < 20 && !r.cancel; ++i)
        {
            host::ProcessBlock b;
            b.frames = kBlock;
            b.out[0] = l.data();
            b.out[1] = rr.data();
            if (i == 0 || i == 19)
            {
                b.params = job.overrides.data();
                b.paramCount = uint32_t(job.overrides.size());
            }
            plugin.Process(b);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        host::PhraseResult res;
        if (!r.cancel) res = host::RenderNotes(plugin, job.notes, r.rate, kBlock, {}, &r.cancel, job.tail);
        plugin.StopProcessing();
        if (r.cancel)
        {
            r.finished = true;
            return;
        }

        json played = json::array();
        for (const auto& n : job.notes)
            played.push_back({{"note", host::NoteName(n.note)}, {"midi", n.note}, {"start", n.start}, {"length", n.length}, {"velocity", n.velocity}});
        {
            const auto wav = host::WavFloat32(res.l, res.r, r.rate);
            std::ofstream f(std::filesystem::u8path(wavPath), std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(wav.data()), std::streamsize(wav.size()));
        }
        json info = {{"render_id", r.id},
                     {"instance", id},
                     {"synth", synth},
                     {"sample_rate", r.rate},
                     {"channels", 2},
                     {"frames", res.l.size()},
                     {"played", played},
                     {"tail_cut_with_fade", res.faded},
                     {"wav", wavPath},
                     {"uri", RenderUri(r.id)},
                     {"analysis", host::AnalyzeSound(res.l, res.r, r.rate, job.notes)}};
        if (!job.label.empty()) info["label"] = job.label;
        if (!job.applied.empty()) info["changed_for_this_render"] = job.applied;
        if (res.nonFinite) info["non_finite_samples"] = res.nonFinite;
        if (!job.comparePath.empty())
        {
            std::vector<float> al, ar;
            int rate = 0;
            if (ReadWav(std::filesystem::u8path(job.comparePath), al, ar, rate))
            {
                info["compared_to"] = job.compareId;
                info["comparison"] = CompareSound(al, ar, res.l, res.r, job.compareAnalysis, info["analysis"], r.rate);
            }
            else
                info["comparison"] = "render " + job.compareId + " is gone";
        }
        const bool silent = res.peak < host::kPreviewSilentPeak;
        if (!silent && job.spectrogram)
        {
            r.images.push_back(mcp::TextContent("Spectrogram: time to the right, log frequency up (20 Hz at the bottom, 20 kHz at the top; faint lines at "
                                                "C1..C9), level as color from black (90 dB down) through purple and orange to white; "
                                                "faint vertical lines every 0.5 s."));
            r.images.push_back(mcp::ImageContent(host::SpectrogramPng(res.l, res.r, r.rate)));
        }
        if (!silent && job.spectrum && !job.notes.empty())
        {
            const auto& first = *std::min_element(job.notes.begin(), job.notes.end(), [](const host::Note& a, const host::Note& b) { return a.start < b.start; });
            const double from = first.start + std::min(0.1, first.length * 0.3);
            const double to = std::min(first.start + first.length, from + 1.0);
            r.images.push_back(mcp::TextContent("Spectrum of the first note held (" + host::NoteName(first.note) +
                                                "): log frequency to the right (20 Hz .. 20 kHz, lines at C1..C9), level up (0 dB = the strongest "
                                                "component, 10 dB grid down to -100 dB); orange ticks at the top mark the note's harmonics."));
            r.images.push_back(mcp::ImageContent(host::SpectrumPng(res.l, res.r, r.rate, from, to, 440.0 * std::pow(2.0, (first.note - 69) / 12.0))));
        }
        r.info = std::move(info);
        r.finished = true;
    });
    return true;
}

json McpHub::ReadRender(const json& args)
{
    const std::string id = ArgString(args, "render_id");
    if (!ValidRenderId(id)) throw std::runtime_error("\"render_id\" is a render's id, as render gives it (r...)");
    std::vector<float> l, r;
    int rate = 0;
    if (!ReadWav(RendersFolder() / (id + ".wav"), l, r, rate)) throw std::runtime_error("render " + id + " is gone (the newest 64 are kept)");
    const double total = double(l.size()) / rate;
    const double from = std::clamp(ArgDouble(args, "start_s", 0.0), 0.0, total);
    const double to = std::clamp(ArgDouble(args, "end_s", total), from, total);
    const size_t a = size_t(from * rate), b = std::min(l.size(), size_t(to * rate));
    std::vector<float> wl(l.begin() + long(a), l.begin() + long(b)), wr(r.begin() + long(a), r.begin() + long(b));
    const std::string format = ArgString(args, "format").empty() ? "f32" : ArgString(args, "format");
    const bool mono = ArgString(args, "channels") == "mono";
    if (mono)
        for (size_t i = 0; i < wl.size(); ++i) wl[i] = 0.5f * (wl[i] + wr[i]);
    float peak = 0;
    for (size_t i = 0; i < wl.size(); ++i) peak = std::max({peak, std::fabs(wl[i]), mono ? 0.0f : std::fabs(wr[i])});
    std::vector<uint8_t> wav;
    if (format == "f32")
        wav = host::WavFloat32(wl, mono ? wl : wr, rate);
    else if (format == "s16")
        wav = WavPcm16(wl, mono ? nullptr : &wr, rate);
    else
        throw std::runtime_error("\"format\" is f32 (32-bit float, as rendered) or s16 (16-bit PCM, clipped at full scale)");
    if (wav.size() > (24u << 20)) throw std::runtime_error("over 24 MB: give start_s and end_s, or s16, or mono");
    json meta = {{"render_id", id},
                 {"uri", RenderUri(id)},
                 {"sample_rate", rate},
                 {"channels", format == "s16" && mono ? 1 : 2},
                 {"sample_format", format == "f32" ? "32-bit float, as rendered (not normalized)" : "16-bit PCM (not normalized)"},
                 {"start_s", from},
                 {"end_s", to},
                 {"frames", wl.size()},
                 {"peak", peak},
                 {"peak_dbfs", Round1(Db(peak))},
                 {"bytes", wav.size()}};
    if (mono && format == "f32") meta["note"] = "the mono mix in both channels of the 32-bit float file";
    json content = json::array({mcp::TextContent(meta.dump()),
                                {{"type", "resource"}, {"resource", {{"uri", RenderUri(id)}, {"mimeType", "audio/wav"}, {"blob", mcp::Base64Of(wav)}}}}});
    return {{"content", content}, {"isError", false}};
}

json McpHub::CompareRenders(const json& args)
{
    const std::string a = ArgString(args, "reference"), b = ArgString(args, "render_id");
    std::vector<float> al, ar, bl, br;
    int rate = 0;
    if (!ValidRenderId(a) || !ReadWav(RendersFolder() / (a + ".wav"), al, ar, rate)) throw std::runtime_error("no render " + a);
    if (!ValidRenderId(b) || !ReadWav(RendersFolder() / (b + ".wav"), bl, br, rate)) throw std::runtime_error("no render " + b);
    const RenderRecord* ra = FindRender(a);
    const RenderRecord* rb = FindRender(b);
    json out = CompareSound(al, ar, bl, br, ra ? ra->analysis : json::object(), rb ? rb->analysis : json::object(), rate);
    out["reference"] = a;
    out["render_id"] = b;
    return out;
}

// ---------------------------------------------------------------------------- sample.cloud

namespace
{
std::string JStr(const json& j, const char* k)
{
    const auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

/// The sample.cloud product of a synth, or null.
const PluginProduct* ProductOfSynth(const std::vector<PluginProduct>& products, const host::PluginDesc& d)
{
    for (const auto& p : products)
        if (PluginIsProduct(d, p)) return &p;
    return nullptr;
}

/// A preset of the search as the model sees it.
json CloudPresetJson(const samplecloud::Asset& a, const std::set<std::string>& installedSlugs)
{
    json j = {{"id", a.id}, {"title", a.title}};
    const json preset = a.raw.contains("preset") && a.raw["preset"].is_object() ? a.raw["preset"] : json::object();
    if (const auto pl = preset.find("plugin"); pl != preset.end() && pl->is_object())
    {
        const std::string slug = JStr(*pl, "slug");
        j["synth"] = {{"slug", slug}, {"name", JStr(*pl, "name")}, {"installed", installedSlugs.count(slug) > 0}};
    }
    if (const std::string c = JStr(preset, "category"); !c.empty()) j["category"] = c;
    std::string author = JStr(preset, "author");
    if (author.empty()) author = a.author;
    if (!author.empty()) j["author"] = author;
    if (!a.tags.empty()) j["tags"] = a.tags;
    if (!a.description.empty()) j["description"] = a.description.size() > 300 ? a.description.substr(0, 300) + "..." : a.description;
    if (a.license) j["license"] = a.license->title.empty() ? a.license->slug : a.license->title;
    j["page"] = CloudSession::AssetPageUrl(a.id);
    return j;
}

/// A result a worker thread leaves for the main thread.
struct Pending
{
    std::mutex mutex;
    bool done = false;
    json value;
    std::string error;
};
} // namespace

void McpHub::InBackground(uint32_t instance, Reply reply, std::function<json()> work, int timeoutMs)
{
    auto pending = std::make_shared<Pending>();
    std::thread([pending, work = std::move(work)] {
        json value;
        std::string error;
        try
        {
            value = work();
        }
        catch (const std::exception& ex)
        {
            error = ex.what();
        }
        std::lock_guard<std::mutex> lock(pending->mutex);
        pending->value = std::move(value);
        pending->error = std::move(error);
        pending->done = true;
    }).detach();
    Op op;
    op.instance = instance;
    op.deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    op.reply = reply;
    op.step = [pending, reply](bool timedOut) {
        std::lock_guard<std::mutex> lock(pending->mutex);
        if (!pending->done)
        {
            if (timedOut) reply(mcp::ToolError("sample.cloud did not answer in time; try again"));
            return timedOut;
        }
        if (!pending->error.empty()) reply(mcp::ToolError(pending->error));
        else reply(Ok(pending->value));
        return true;
    };
    m_ops.push_back(std::move(op));
}

void McpHub::WithProducts(Entry& e, Reply reply, std::function<void(Entry& e, Reply reply)> then)
{
    CloudSession& cloud = e.plugin->Cloud();
    bool loaded = false, loading = false;
    cloud.Read([&](const CloudSession::View& v) {
        loaded = v.productsLoaded;
        loading = v.productsLoading;
    });
    if (loaded) return then(e, reply);
    if (!loading) cloud.LoadProducts();
    const uint32_t id = e.id;
    Op op;
    op.instance = id;
    op.deadline = Clock::now() + std::chrono::seconds(30);
    op.reply = reply;
    op.step = [this, id, reply, then](bool timedOut) {
        Entry* e = ById(id);
        if (!e) return true;
        bool loaded = false, loading = false;
        std::string error;
        e->plugin->Cloud().Read([&](const CloudSession::View& v) {
            loaded = v.productsLoaded;
            loading = v.productsLoading;
            error = v.productsError;
        });
        if (loaded)
        {
            then(*e, reply);
            return true;
        }
        if (!loading || timedOut)
        {
            reply(mcp::ToolError("could not get the list of synths from sample.cloud: " + (error.empty() ? std::string("no answer") : error)));
            return true;
        }
        return false;
    };
    m_ops.push_back(std::move(op));
}

void McpHub::WithCloudData(Entry& e, Reply reply, std::function<void(Entry& e, Reply reply)> then)
{
    // the profiles sample.cloud sent before, from the disk cache, until it answers again
    static std::once_flag cacheRead;
    std::call_once(cacheRead, [] {
        std::ifstream in(ProfilesCacheFile(), std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        const json cached = json::parse(text.str(), nullptr, false);
        if (!cached.is_discarded()) RememberServerProfiles(cached, SCC_VERSION, false);
    });
    const double age = PhrasesAge(), profilesAge = ServerProfilesAge();
    if (age >= 0.0 && age < 600.0 && profilesAge >= 0.0 && profilesAge < 600.0) return then(e, reply);
    // offline, or a server without /v1/phrases: ask again in a minute, not on every render
    const auto now = Clock::now();
    if (m_phrasesAsked.time_since_epoch().count() != 0 && now - m_phrasesAsked < std::chrono::seconds(60)) return then(e, reply);
    auto client = e.plugin->Cloud().Client();
    if (!client) return then(e, reply);
    m_phrasesAsked = now;
    struct Fetch
    {
        std::mutex mutex;
        bool done = false;
    };
    auto fetch = std::make_shared<Fetch>();
    std::thread([client, fetch] {
        int status = 0;
        auto r = client->Call("GET", "/v1/phrases", {}, nullptr, samplecloud::Client::Auth::None, {}, &status);
        if (r)
        {
            const PhraseBook book = ParsePhraseBook(*r);
            if (!book.phrases.empty()) RememberPhrases(book);
        }
        // the synth profiles: a new synth needs no Chameleon release; kept on disk for offline use
        auto profiles = client->Call("GET", "/v1/synth-profiles", {}, nullptr, samplecloud::Client::Auth::None, {}, &status);
        if (profiles && profiles->is_object() && profiles->contains("profiles"))
        {
            RememberServerProfiles(*profiles, SCC_VERSION, true);
            std::ofstream out(ProfilesCacheFile(), std::ios::binary | std::ios::trunc);
            out << profiles->dump();
        }
        std::lock_guard<std::mutex> lock(fetch->mutex);
        fetch->done = true;
    }).detach();
    const uint32_t id = e.id;
    Op op;
    op.instance = id;
    op.deadline = Clock::now() + std::chrono::seconds(5);
    op.reply = reply;
    op.step = [this, id, reply, then, fetch](bool timedOut) {
        {
            std::lock_guard<std::mutex> lock(fetch->mutex);
            if (!fetch->done && !timedOut) return false;
        }
        // an older server, or none in reach: the phrases and profiles it sent before, or Chameleon's own
        if (Entry* e = ById(id)) then(*e, reply);
        else reply(mcp::ToolError("the Chameleon instance is gone"));
        return true;
    };
    m_ops.push_back(std::move(op));
}

void McpHub::LoadAndCheck(Entry& e, const std::vector<uint8_t>& own, Reply reply, ReadBack check, const std::string& what, bool checkTypes)
{
    auto& hosted = *e.plugin->m_hosted;
    if (std::vector<uint8_t> now; checkTypes && hosted.SaveOwnState(now))
        if (const std::string wrong = CheckStateTypes(now, own); !wrong.empty())
            throw std::runtime_error(wrong + ". " + hosted.Desc().name + " did not get it; its state is unchanged");
    std::vector<uint8_t> before;
    hosted.SaveState(before);
    hosted.NameNext((what.empty() ? SoundName(own, e.plugin->m_preset.title) : what) + " (from an AI assistant)");
    if (!hosted.LoadOwnState(own)) throw std::runtime_error(hosted.Desc().name + " did not take the changed state");
    // Vital takes a broken state with a message box and reports success: the assistant has to know
    if (const std::string said = hosted.LoadMessage(); !said.empty())
    {
        const bool back = !before.empty() && hosted.LoadState(before);
        throw std::runtime_error(hosted.Desc().name + " showed the user an error: \"" + said + "\"" + (back ? "; its state is back as it was" : ""));
    }
    // true when replied
    auto attempt = [reply, check](Entry& e, bool last) {
        ChameleonPlugin& p = *e.plugin;
        std::vector<uint8_t> now;
        if (!p.m_hosted || !p.m_hosted->SaveOwnState(now)) now.clear();
        json r;
        try
        {
            r = check(e, now, last);
        }
        catch (const std::exception& ex)
        {
            reply(mcp::ToolError(ex.what()));
            return true;
        }
        if (r.is_null()) return false;
        e.touched.clear();
        p.m_hostedParamsChanged.fetch_or(1);
        p.MarkDirty();
        reply(Ok(r));
        return true;
    };
    if (attempt(e, false)) return;
    const uint32_t id = e.id;
    Op op;
    op.instance = id;
    op.deadline = Clock::now() + std::chrono::seconds(2);
    op.reply = reply;
    op.step = [this, id, reply, attempt](bool timedOut) {
        Entry* e = ById(id);
        if (!e || !e->plugin->m_hosted)
        {
            reply(mcp::ToolError("the Chameleon instance or its synth is gone"));
            return true;
        }
        return attempt(*e, timedOut);
    };
    m_ops.push_back(std::move(op));
}

namespace
{
/// The user's sample.cloud client, or an error the assistant can pass on when they are signed out.
std::shared_ptr<samplecloud::Client> SignedInClient(CloudSession& cloud)
{
    CloudSession::Account account = CloudSession::Account::Checking;
    cloud.Read([&](const CloudSession::View& v) { account = v.account; });
    if (account == CloudSession::Account::SignedOut || account == CloudSession::Account::SigningIn)
        throw std::runtime_error("the user is not signed in to sample.cloud: ask them to sign in in Chameleon's window (Settings > Account)");
    return cloud.Client();
}

/// One of the user's uploaded presets as GET /v1/me/presets gives it, for the assistant.
json MyPresetJson(const json& p)
{
    json j = {{"id", JStr(p, "id")}, {"title", JStr(p, "title")}, {"status", JStr(p, "status")}};
    if (const auto pl = p.find("plugin"); pl != p.end() && pl->is_object()) j["synth"] = {{"slug", JStr(*pl, "slug")}, {"name", JStr(*pl, "name")}};
    j["category"] = JStr(p, "category");
    j["tags"] = p.contains("tags") && p["tags"].is_array() ? p["tags"] : json::array();
    if (const std::string d = JStr(p, "description"); !d.empty()) j["description"] = d.size() > 300 ? d.substr(0, 300) + "..." : d;
    j["page"] = JStr(p, "page_url");
    if (const auto r = p.find("revision"); r != p.end() && r->is_number_integer()) j["revision"] = *r;
    if (const std::string u = JStr(p, "updated_at"); !u.empty()) j["updated"] = u;
    return j;
}

std::vector<std::string> StringList(const json& args, const char* key)
{
    std::vector<std::string> out;
    const auto it = args.find(key);
    if (it == args.end() || it->is_null()) return out;
    if (!it->is_array()) throw std::runtime_error(std::string(key) + " must be a list of strings");
    for (const auto& t : *it)
    {
        if (!t.is_string()) throw std::runtime_error(std::string(key) + " must be a list of strings");
        out.push_back(t.get<std::string>());
    }
    return out;
}
} // namespace

void McpHub::ListMyCloudPresets(Entry& e, const json& args, Reply reply)
{
    auto client = SignedInClient(e.plugin->Cloud());
    const std::string query = Lower(ArgString(args, "query"));
    InBackground(e.id, reply, [client, query]() -> json {
        auto r = client->Call("GET", "/v1/me/presets", {}, nullptr, samplecloud::Client::Auth::Required);
        if (!r) throw std::runtime_error("could not list the user's presets on sample.cloud: " + CloudSession::Describe(r.error()));
        json presets = json::array();
        if (const auto d = r->find("data"); d != r->end() && d->is_array())
            for (const auto& p : *d)
            {
                json j = MyPresetJson(p);
                if (!query.empty())
                {
                    const std::string hay = Lower(j["title"].get<std::string>() + " " + JStr(j.value("synth", json::object()), "name") + " " +
                                                  JStr(j.value("synth", json::object()), "slug"));
                    if (hay.find(query) == std::string::npos) continue;
                }
                presets.push_back(std::move(j));
            }
        json out = {{"presets", presets}};
        // the categories an upload may have: the same list set_cloud_preset_tags takes
        if (auto c = client->Call("GET", "/v1/me/presets/upload-config", {}, nullptr, samplecloud::Client::Auth::Required))
            if (const auto cats = c->find("categories"); cats != c->end() && cats->is_array())
            {
                json names = json::array();
                for (const auto& x : *cats) names.push_back(JStr(x, "name"));
                out["categories"] = names;
            }
        return out;
    });
}

void McpHub::SetCloudPresetTags(Entry& e, const json& args, Reply reply)
{
    const std::string assetId = ArgString(args, "id");
    if (assetId.empty()) throw std::runtime_error("give id: one of the user's presets from list_my_cloud_presets");
    const std::string category = ArgString(args, "category");
    const bool replace = args.contains("tags") && !args["tags"].is_null();
    const std::vector<std::string> tags = StringList(args, "tags"), add = StringList(args, "add_tags"), remove = StringList(args, "remove_tags");
    std::optional<std::string> title, description;
    if (args.contains("title") && !args["title"].is_null()) title = ArgString(args, "title");
    if (args.contains("description") && !args["description"].is_null()) description = ArgString(args, "description");
    if (title && title->find_first_not_of(' ') == std::string::npos) throw std::runtime_error("the title is empty");
    if (category.empty() && !replace && add.empty() && remove.empty() && !title && !description)
        throw std::runtime_error("give title, description, category, tags, add_tags or remove_tags");
    auto client = SignedInClient(e.plugin->Cloud());
    InBackground(e.id, reply, [client, assetId, category, replace, tags, add, remove, title, description]() -> json {
        json body = json::object();
        if (title) body["title"] = *title;
        if (description) body["description"] = *description;
        if (!category.empty()) body["category"] = category;
        if (replace || !add.empty() || !remove.empty())
        {
            std::vector<std::string> next = tags;
            if (!replace)
            {
                // add and remove work on the tags it has now
                auto r = client->Call("GET", "/v1/me/presets", {}, nullptr, samplecloud::Client::Auth::Required);
                if (!r) throw std::runtime_error("could not read the preset's tags on sample.cloud: " + CloudSession::Describe(r.error()));
                bool found = false;
                if (const auto d = r->find("data"); d != r->end() && d->is_array())
                    for (const auto& p : *d)
                        if (JStr(p, "id") == assetId && p.contains("tags") && p["tags"].is_array())
                        {
                            found = true;
                            for (const auto& t : p["tags"])
                                if (t.is_string()) next.push_back(t.get<std::string>());
                        }
                        else if (JStr(p, "id") == assetId)
                            found = true;
                if (!found) throw std::runtime_error(assetId + " is not one of the user's uploaded presets: only those can be edited (list_my_cloud_presets)");
            }
            for (const auto& t : add) next.push_back(t);
            std::vector<std::string> kept;
            for (const auto& t : next)
            {
                const std::string l = Lower(t);
                bool drop = false;
                for (const auto& r : remove) drop = drop || Lower(r) == l;
                for (const auto& k : kept) drop = drop || Lower(k) == l;
                if (!drop) kept.push_back(t);
            }
            body["tags"] = kept;
        }
        int status = 0;
        auto r = client->Call("PATCH", "/v1/me/presets/" + assetId, {}, body, samplecloud::Client::Auth::Required, {}, &status);
        if (!r)
        {
            const auto& err = r.error();
            if (err.status == 404)
            {
                // a server from before this route answers 404 too: tell the two apart
                bool mine = false;
                if (auto l = client->Call("GET", "/v1/me/presets", {}, nullptr, samplecloud::Client::Auth::Required))
                    if (const auto d = l->find("data"); d != l->end() && d->is_array())
                        for (const auto& p : *d) mine = mine || JStr(p, "id") == assetId;
                if (mine) throw std::runtime_error("sample.cloud cannot change presets' tags yet (its server is older than this Chameleon)");
                throw std::runtime_error(assetId + " is not one of the user's uploaded presets: only those can be edited (list_my_cloud_presets)");
            }
            if (err.status == 403)
                throw std::runtime_error("the user's sign-in cannot edit presets: ask them to open Upload in Chameleon's window and click "
                                         "\"Sign in again\"");
            throw std::runtime_error("sample.cloud did not take the change: " + CloudSession::Describe(err));
        }
        json out = {{"id", assetId}, {"category", JStr(*r, "category")}, {"tags", r->contains("tags") ? (*r)["tags"] : json::array()},
                    {"page", JStr(*r, "page_url")}};
        // a server from before it took these drops them without a word
        if ((title && !r->contains("title")) || (description && !r->contains("description")))
            out["note"] = "sample.cloud did not change the title or the description: its server is older than this Chameleon";
        if (r->contains("title")) out["title"] = JStr(*r, "title");
        if (r->contains("description")) out["description"] = JStr(*r, "description");
        return out;
    });
}

json McpHub::UploadStatus(Entry& e)
{
    ChameleonPlugin& p = *e.plugin;
    if (p.UploadPreparing() || p.m_pendingUpload) return {{"status", "rendering"}, {"stage", "Chameleon is rendering the preview"}};
    json out = {{"status", "none"}};
    p.Cloud().Read([&](const CloudSession::View& v) {
        if (v.uploading) out = {{"status", "uploading"}, {"stage", v.uploadStage}};
        else if (v.uploadDone)
            out = {{"status", "done"},       {"id", v.uploadedAssetId},       {"page", v.uploadedPageUrl},
                   {"title", v.uploadedTitle}, {"synth", v.uploadedSynth},    {"category", v.uploadedCategory},
                   {"public", v.uploadedPublic}, {"with_preview", v.uploadedPreview},
                   {"updated", v.uploadedUpdate}, {"revision", v.uploadedRevision}};
        else if (!v.uploadError.empty()) out = {{"status", "failed"}, {"error", v.uploadError}};
    });
    if (out["status"] == "none" && !p.m_uploadPrepareError.empty()) out = {{"status", "failed"}, {"error", p.m_uploadPrepareError}};
    return out;
}

namespace
{
bool Given(const json& args, const char* key) { return args.contains(key) && !args[key].is_null(); }

std::string Trim(const std::string& s)
{
    const size_t a = s.find_first_not_of(' ');
    return a == std::string::npos ? std::string() : s.substr(a, s.find_last_not_of(' ') - a + 1);
}

template <class List, class Field>
std::string Names(const List& list, Field field)
{
    std::string out;
    for (const auto& x : list) out += (out.empty() ? "" : ", ") + x.*field;
    return out;
}

/// The upload form's fields an assistant gave (upload_preset, fill_upload_form), checked against
/// what sample.cloud offers; what it left out stays unset.
struct FormArgs
{
    std::optional<std::string> title, description;
    int category = -1; ///< index into the config's categories
    int license = -1;  ///< index into its licenses
    std::optional<std::vector<std::string>> tags;
    std::optional<bool> makePublic;
    std::string author;
};

/// Throws on an argument of the wrong type, before anything is asked of sample.cloud.
void CheckFormArgTypes(const json& args)
{
    (void)StringList(args, "tags");
    for (const char* key : {"id", "title", "description", "category", "license", "author"}) (void)ArgString(args, key);
    if (Given(args, "public") && !args["public"].is_boolean()) throw std::runtime_error("\"public\" must be true or false");
}

FormArgs ReadFormArgs(const json& args, const UploadConfig& c)
{
    FormArgs f;
    if (Given(args, "title"))
    {
        f.title = Trim(ArgString(args, "title"));
        if (int64_t(f.title->size()) > c.titleChars) throw std::runtime_error("title is longer than " + std::to_string(c.titleChars) + " characters");
    }
    if (Given(args, "description"))
    {
        f.description = ArgString(args, "description");
        if (int64_t(f.description->size()) > c.descriptionChars)
            throw std::runtime_error("description is longer than " + std::to_string(c.descriptionChars) + " characters");
    }
    if (const std::string category = Trim(ArgString(args, "category")); !category.empty())
    {
        f.category = CategoryFromHints(c, {category});
        if (f.category < 0) throw std::runtime_error("\"" + category + "\" is not a category: one of " + Names(c.categories, &UploadConfig::Category::name));
    }
    if (const std::string license = Lower(Trim(ArgString(args, "license"))); !license.empty())
    {
        for (size_t i = 0; i < c.licenses.size() && f.license < 0; ++i)
            if (Lower(c.licenses[i].slug) == license || Lower(c.licenses[i].title) == license) f.license = int(i);
        if (f.license < 0) throw std::runtime_error("\"" + license + "\" is not a license: one of " + Names(c.licenses, &UploadConfig::License::slug));
    }
    if (Given(args, "tags")) f.tags = CleanTags(StringList(args, "tags"), c.maxTags);
    if (Given(args, "public")) f.makePublic = args["public"].get<bool>();
    f.author = Trim(ArgString(args, "author"));
    return f;
}

/// The user's preset "id" names for an update, as sample.cloud has it now (WithUploadConfig loaded
/// them). Throws where it cannot be updated from the synth hosted here.
MyPreset PresetToUpdate(ChameleonPlugin& p, const host::PluginDesc& synth, const UploadConfig& c, const json& args)
{
    const std::string id = ArgString(args, "id");
    if (Given(args, "license") || Given(args, "public"))
        throw std::runtime_error("an update keeps the preset's license and whether it is public: leave out license and public");
    if (!c.updates) throw std::runtime_error("sample.cloud cannot update a preset's sound yet (its server is older than this Chameleon)");
    std::optional<MyPreset> mine;
    p.Cloud().Read([&](const CloudSession::View& v) {
        if (const auto it = v.mine.find(id); it != v.mine.end()) mine = it->second;
    });
    if (!mine) throw std::runtime_error(id + " is not one of the user's uploaded presets: only those can be updated (list_my_cloud_presets)");
    if (mine->status == "rejected") throw std::runtime_error("\"" + mine->title + "\" was taken down by a moderator and cannot be updated");
    if (!CanUpdatePreset(c, *mine, host::FormatName(synth.format)))
        throw std::runtime_error("\"" + mine->title + "\" is a " + mine->presetFormat + " file and the synth is loaded as " +
                                 (synth.format == host::Format::Clap ? "CLAP" : "VST3") + ": load_synth its other format first, or upload a new preset");
    const PresetInfo& loaded = p.Preset();
    if (loaded.assetId == id && loaded.revision > 0 && loaded.revision < mine->revision && !ArgFlag(args, "overwrite"))
        throw std::runtime_error("\"" + mine->title + "\" was changed on sample.cloud since it was loaded here (revision " +
                                 std::to_string(mine->revision) + " there, " + std::to_string(loaded.revision) +
                                 " here): ask the user, then overwrite: true replaces that version, or leave out id for a new preset");
    return *mine;
}

/// Throws while an upload of the instance is being prepared or sent.
void CheckNoUpload(ChameleonPlugin& p, bool preparing)
{
    bool busy = false;
    p.Cloud().Read([&](const CloudSession::View& v) { busy = v.uploading; });
    if (busy || preparing) throw std::runtime_error("an upload is running: upload_preset with status: true tells how it goes");
}
} // namespace

void McpHub::WithUploadConfig(Entry& e, Reply reply, std::function<void(Entry& e, const UploadConfig& c, Reply reply)> then)
{
    CloudSession& cloud = e.plugin->Cloud();
    (void)SignedInClient(cloud); // throws when signed out
    cloud.LoadUploadConfig();    // fresh: the limits count today's uploads
    const uint32_t id = e.id;
    Op op;
    op.instance = id;
    op.deadline = Clock::now() + std::chrono::seconds(30);
    op.reply = reply;
    op.step = [this, id, reply, then](bool timedOut) {
        Entry* e = ById(id);
        if (!e)
        {
            reply(mcp::ToolError("the Chameleon instance was closed"));
            return true;
        }
        bool loading = false, loaded = false, needsSignIn = false;
        std::string error;
        UploadConfig c;
        e->plugin->Cloud().Read([&](const CloudSession::View& v) {
            loading = v.uploadConfigLoading;
            loaded = v.uploadConfigLoaded;
            needsSignIn = v.uploadNeedsSignIn;
            error = v.uploadConfigError;
            if (!loading && loaded) c = v.uploadConfig;
        });
        if (needsSignIn)
            throw std::runtime_error("the user's sign-in cannot upload presets: ask them to open Upload in Chameleon's window and click "
                                     "\"Sign in again\"");
        if (loading && !timedOut) return false;
        if (loading || !loaded) throw std::runtime_error("could not get the upload form from sample.cloud: " + (error.empty() ? std::string("no answer") : error));
        if (!c.emailVerified)
            throw std::runtime_error("the user has not confirmed their email address on sample.cloud, and uploads need it: ask them to "
                                     "confirm it on their account page (" + c.accountUrl + ")");
        if (c.categories.empty() || c.licenses.empty()) throw std::runtime_error("sample.cloud sent no categories or licenses for uploads");
        then(*e, c, reply);
        return true;
    };
    m_ops.push_back(std::move(op));
}

void McpHub::UploadPreset(Entry& e, const json& args, Reply reply)
{
    if (ArgFlag(args, "status")) return reply(Ok(UploadStatus(e)));
    ChameleonPlugin& p = *e.plugin;
    if (!p.m_hosted) throw std::runtime_error("no synth is loaded in instance " + std::to_string(e.id) + ": load_synth first");
    if (!ArgFlag(args, "rights"))
        throw std::runtime_error("set rights: true, and only once the user confirmed they made this preset or may share it under the license");
    CheckNoUpload(p, p.UploadPreparing() || p.m_pendingUpload);
    CheckFormArgTypes(args);
    const auto until = Clock::now() + std::chrono::seconds(105); // the MCP call itself gives up at 120 s

    WithUploadConfig(e, reply, [this, args, until](Entry& e, const UploadConfig& c, Reply reply) {
        ChameleonPlugin& p = *e.plugin;
        CheckNoUpload(p, p.UploadPreparing() || p.m_pendingUpload);
        const FormArgs f = ReadFormArgs(args, c);
        const auto d = p.CurrentUploadDefaults();
        PresetUpload u;
        std::optional<MyPreset> mine;
        if (Given(args, "id")) mine = PresetToUpdate(p, p.m_hosted->Desc(), c, args);
        u.title = f.title ? *f.title : mine ? mine->title : Trim(d.title);
        if (u.title.empty()) throw std::runtime_error("give title: the synth names no patch");
        if (int64_t(u.title.size()) > c.titleChars) throw std::runtime_error("the patch's name is longer than " + std::to_string(c.titleChars) + " characters: give title");
        u.description = f.description ? *f.description : mine ? mine->description : d.description;
        if (int64_t(u.description.size()) > c.descriptionChars)
            throw std::runtime_error("the patch's comment is longer than " + std::to_string(c.descriptionChars) + " characters: give description");
        const int cat = f.category >= 0 ? f.category : CategoryFromHints(c, mine ? std::vector<std::string>{mine->category} : d.categoryHints);
        if (cat < 0) throw std::runtime_error("give category: one of " + Names(c.categories, &UploadConfig::Category::name));
        u.category = c.categories[size_t(cat)].name;
        const size_t lic = f.license >= 0 ? size_t(f.license) : 0;
        u.license = c.licenses[lic].slug;
        u.makePublic = f.makePublic.value_or(true);
        u.tags = f.tags.value_or(mine ? mine->tags : std::vector<std::string>{});
        if (mine)
        {
            u.assetId = mine->id;
            u.baseRevision = mine->revision;
            u.makePublic = mine->IsPublic();
        }
        std::string author = c.authorName;
        if (author.empty())
        {
            if (f.author.empty())
                throw std::runtime_error("the user has no author name on sample.cloud yet: ask them which name the preset should credit "
                                         "(it is saved to their account) and give it as author");
            author = u.setAuthorName = f.author;
        }
        json credited = {{"author", author}, {"tags", u.tags}};
        credited["license"] = mine ? mine->license : c.licenses[lic].title.empty() ? u.license : c.licenses[lic].title;
        if (!d.patchAuthor.empty() && Lower(d.patchAuthor) != Lower(author))
            credited["note"] = "the synth names " + d.patchAuthor + " as the patch's author";

        p.Cloud().ClearUpload();
        std::string error;
        const auto& catInfo = c.categories[size_t(cat)];
        // an update keeps the sequence the preset's preview plays, unless it was deleted
        const UploadSequence* sequence = mine ? c.Sequence(mine->previewSequence) : nullptr;
        if (!p.StartUpload(std::move(u), RendersToMake(c, catInfo.phrase, catInfo.root, sequence), c.previewBytes, error)) throw std::runtime_error(error);

        // then until sample.cloud has it, or the call's time is nearly up
        const uint32_t id = e.id;
        Op op;
        op.instance = id;
        op.deadline = until;
        op.reply = reply;
        op.step = [this, id, reply, credited](bool timedOut) {
            Entry* e = ById(id);
            if (!e)
            {
                reply(mcp::ToolError("the Chameleon instance was closed"));
                return true;
            }
            json status = UploadStatus(*e);
            const std::string s = status.value("status", "");
            if (s == "done")
            {
                status.update(credited);
                reply(Ok(status));
                return true;
            }
            if (s == "failed") throw std::runtime_error("the upload failed: " + status.value("error", std::string()));
            if (s == "none") throw std::runtime_error("the upload was cancelled in Chameleon's window");
            if (!timedOut) return false;
            status["next"] = "still going: upload_preset with status: true tells how it ends";
            reply(Ok(status));
            return true;
        };
        m_ops.push_back(std::move(op));
    });
}

void McpHub::FillUploadForm(Entry& e, const json& args, Reply reply)
{
    ChameleonPlugin& p = *e.plugin;
    if (!p.m_hosted) throw std::runtime_error("no synth is loaded in instance " + std::to_string(e.id) + ": load_synth first");
    CheckNoUpload(p, p.UploadPreparing() || p.m_pendingUpload);
    CheckFormArgTypes(args);
    WithUploadConfig(e, reply, [args](Entry& e, const UploadConfig& c, Reply reply) {
        ChameleonPlugin& p = *e.plugin;
        const FormArgs f = ReadFormArgs(args, c);
        const auto d = p.CurrentUploadDefaults();
        UploadFormFill fill;
        fill.title = f.title;
        fill.description = f.description;
        std::optional<MyPreset> mine;
        if (Given(args, "id"))
        {
            // what the assistant left out is as the preset has it
            mine = PresetToUpdate(p, p.m_hosted->Desc(), c, args);
            fill.updateId = mine->id;
            if (!f.title) fill.title = mine->title;
            if (!f.description) fill.description = mine->description;
            fill.category = mine->category;
        }
        if (f.category >= 0) fill.category = c.categories[size_t(f.category)].name;
        if (f.license >= 0) fill.license = c.licenses[size_t(f.license)].slug;
        fill.tags = f.tags;
        if (mine && !f.tags) fill.tags = mine->tags;
        fill.makePublic = mine ? mine->IsPublic() : f.makePublic.value_or(true);
        if (c.authorName.empty()) fill.author = f.author;
        p.FillUploadForm(fill);

        // what the form shows now: the fields given, the rest as the window fills them in
        const int cat = f.category >= 0 ? f.category : CategoryFromHints(c, mine ? std::vector<std::string>{mine->category} : d.categoryHints);
        const size_t lic = f.license >= 0 ? size_t(f.license) : 0;
        json out = {{"title", fill.title ? *fill.title : Trim(d.title)},
                    {"category", cat >= 0 ? json(c.categories[size_t(cat)].name) : json(nullptr)},
                    {"tags", fill.tags.value_or(std::vector<std::string>{})},
                    {"description", fill.description ? *fill.description : d.description},
                    {"license", mine ? mine->license : c.licenses[lic].title.empty() ? c.licenses[lic].slug : c.licenses[lic].title},
                    {"public", *fill.makePublic},
                    {"editor_open", p.m_editor != nullptr}};
        if (mine) out["updates"] = mine->id;
        out["next"] = std::string(p.m_editor ? "Chameleon's window shows the Upload page with these fields" : "the Upload page shows these fields when the user opens Chameleon's window") +
                       "; get_status reads them back. The user uploads them there, or upload_preset with the same fields once they "
                       "confirmed the rights in the chat";
        if (cat < 0) out["missing"] = "a category: the user picks one, or call again with category";
        if (c.authorName.empty() && f.author.empty()) out["author"] = "the user fills in their credit name in the form";
        reply(Ok(out));
    });
}

void McpHub::ListCloudSynths(Entry& e, const json& args, Reply reply)
{
    WithProducts(e, reply, [args](Entry& e, Reply reply) {
        std::vector<PluginProduct> products;
        e.plugin->Cloud().Read([&](const CloudSession::View& v) { products = v.products; });
        const auto installed = MatchInstalled(products, PluginRegistry::Instance().Plugins(false));
        const std::string query = ArgString(args, "query");
        const bool installedOnly = args.value("installed_only", false);
        json out = json::array();
        for (const auto& p : products)
        {
            const auto inst = std::find_if(installed.begin(), installed.end(), [&](const InstalledProduct& i) { return i.product.slug == p.slug; });
            if (installedOnly && inst == installed.end()) continue;
            if (!query.empty() && !Matches(p.name + " " + p.vendor + " " + p.slug, query)) continue;
            json s = {{"slug", p.slug}, {"name", p.name}, {"vendor", p.vendor}, {"installed", inst != installed.end()}};
            if (p.presetCount >= 0) s["presets"] = p.presetCount;
            if (inst != installed.end())
            {
                json formats = json::array();
                for (const auto& d : inst->plugins) formats.push_back(host::FormatName(d.format));
                s["installed_formats"] = formats;
            }
            out.push_back(s);
        }
        json result = {{"synths", out}};
        if (e.plugin->m_hosted)
        {
            const PluginProduct* hosted = ProductOfSynth(products, e.plugin->m_hosted->Desc());
            result["current_synth"] = hosted ? json(hosted->slug) : json(nullptr);
        }
        result["note"] = "search_cloud_presets takes a slug as synth; load_cloud_preset loads an installed synth for its preset";
        reply(Ok(result));
    });
}

void McpHub::SearchCloudPresets(Entry& e, const json& args, Reply reply)
{
    WithProducts(e, reply, [this, args](Entry& e, Reply reply) {
        std::vector<PluginProduct> products;
        e.plugin->Cloud().Read([&](const CloudSession::View& v) { products = v.products; });
        const auto installed = MatchInstalled(products, PluginRegistry::Instance().Plugins(false));
        std::set<std::string> installedSlugs;
        for (const auto& i : installed) installedSlugs.insert(i.product.slug);

        // which synths: the hosted one by default
        std::string synth = Lower(ArgString(args, "synth"));
        std::vector<std::string> slugs;
        std::string searched;
        if (synth.empty() || synth == "current")
        {
            if (!e.plugin->m_hosted)
            {
                if (synth == "current") throw std::runtime_error("no synth is loaded: give synth (a slug from list_cloud_synths, \"installed\" or \"all\")");
                synth = "installed";
            }
            else
            {
                const PluginProduct* p = ProductOfSynth(products, e.plugin->m_hosted->Desc());
                if (!p || p->presetCount == 0)
                    throw std::runtime_error(e.plugin->m_hosted->Desc().name + " has no presets on sample.cloud; list_cloud_synths lists the synths that do");
                slugs.push_back(p->slug);
                searched = p->name;
            }
        }
        if (synth == "installed")
        {
            for (const auto& s : installedSlugs) slugs.push_back(s);
            if (slugs.empty()) throw std::runtime_error("none of the synths on sample.cloud is installed here; synth \"all\" searches them all");
            searched = "the installed synths";
        }
        else if (synth == "all")
            searched = "every synth";
        else if (slugs.empty())
        {
            const PluginProduct* found = nullptr;
            for (const auto& p : products)
                if (Lower(p.slug) == synth || NormalizeName(p.name) == NormalizeName(synth)) found = &p;
            if (!found)
                for (const auto& p : products)
                    if (Matches(p.name + " " + p.slug, synth)) found = &p;
            if (!found) throw std::runtime_error("sample.cloud has no synth \"" + ArgString(args, "synth") + "\"; list_cloud_synths lists them");
            slugs.push_back(found->slug);
            searched = found->name;
        }

        samplecloud::AssetQuery q;
        q.q = ArgString(args, "query");
        q.kind = "preset";
        if (!slugs.empty())
        {
            std::string joined;
            for (const auto& s : slugs) joined += (joined.empty() ? "" : ",") + s;
            q.extra.push_back({"plugin", joined});
        }
        const std::string category = ArgString(args, "category");
        if (!category.empty()) q.extra.push_back({"preset_category", category});
        q.sort = q.q.empty() ? "title" : "";
        q.limit = std::clamp(ArgInt(args, "limit", 20), 1, 60);
        q.cursor = ArgString(args, "cursor");
        q.includeFacets = category.empty() && q.cursor.empty();
        auto client = e.plugin->Cloud().Client();
        InBackground(e.id, reply, [client, q, searched, installedSlugs]() -> json {
            auto r = client->SearchAssets(q);
            if (!r) throw std::runtime_error("the search on sample.cloud failed: " + CloudSession::Describe(r.error()));
            json presets = json::array();
            for (const auto& a : r->items) presets.push_back(CloudPresetJson(a, installedSlugs));
            json out = {{"searched", searched}, {"presets", presets}};
            if (r->total) out["total"] = *r->total;
            if (r->hasMore && !r->nextCursor.empty()) out["next_cursor"] = r->nextCursor;
            if (const auto f = r->facets.find("preset_category"); f != r->facets.end() && !f->second.empty()) out["categories"] = f->second;
            out["note"] = "load_cloud_preset with an id puts the preset into the user's sample.cloud library and loads it here";
            return out;
        });
    });
}

void McpHub::Listen(Entry& e, const json& args, Reply reply)
{
    auto client = SignedInClient(e.plugin->Cloud()); // the endpoint needs a sign-in (catalog:read)
    listen::Request request;
    request.similar = std::clamp(ArgInt(args, "similar", 10), 0, listen::kMaxSimilar);
    request.embedding = args.value("include_embedding", false);
    request.compare = listen::Compare(args);
    for (const char* key : {"kind", "instrument", "pack"})
        if (const std::string v = ArgString(args, key); !v.empty()) request.filters.emplace_back(key, v);
    const bool raw = args.value("raw", false);
    const std::string renderId = ArgString(args, "render_id");
    if (!renderId.empty() && !ValidRenderId(renderId)) throw std::runtime_error("\"render_id\" is a render's id, as render gives it (r...)");

    // sends one render's WAV and replies with what sample.cloud heard
    auto send = [this, client, raw](Entry& e, Reply reply, listen::Request request, const std::string& id, bool rendered) {
        std::vector<float> l, r;
        int rate = 0;
        if (!ReadWav(RendersFolder() / (id + ".wav"), l, r, rate)) return reply(mcp::ToolError("render " + id + " is gone (the newest 64 are kept)"));
        listen::Prepared audio;
        try
        {
            audio = listen::PrepareAudio(l, r, rate);
        }
        catch (const std::exception& ex)
        {
            return reply(mcp::ToolError(ex.what()));
        }
        const std::string url = listen::Url(client->ApiBase(), request);
        InBackground(e.id, reply, [client, url, audio, id, rendered, raw, compare = request.compare]() -> json {
            static const auto transport = samplecloud::MakeDefaultTransport();
            auto token = [&client](bool refresh) {
                auto t = client->AccessToken(refresh);
                if (!t)
                    throw std::runtime_error("the user is not signed in to sample.cloud: ask them to sign in in Chameleon's window (Settings > Account)");
                return *t;
            };
            auto sleep = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
            const json answer = listen::Analyze(*transport, url, audio.wav, token, sleep);
            json out = listen::Summarize(answer);
            json sent = {{"render_id", id}, {"seconds", std::round(audio.seconds * 100.0) / 100.0}, {"format", "48 kHz mono 16-bit WAV, peak at -1 dBFS"}};
            if (!compare.empty()) sent["compare"] = compare;
            // an older server ignores compare and searches the previews: a long note compares poorly with them
            if (compare == "note" && !answer.contains("compare"))
                sent["warning"] = "this sample.cloud server does not know compare=note yet: similar holds previews, which a single "
                                  "long note compares poorly with; give the category's phrase for a fairer search";
            if (audio.cut) sent["note"] = "only the first 30 s were sent: CLAP hears no more";
            if (rendered) sent["rendered"] = "the current sound was rendered first; read_render and compare_renders take this render_id";
            out["sent"] = sent;
            if (raw) out["answer"] = answer;
            else if (answer.contains("embedding")) out["embedding"] = answer["embedding"];
            return out;
        });
    };

    // renders the current sound first when no render is named
    auto withRender = [this, args, renderId, send](Entry& e, Reply reply, listen::Request request) {
        if (!renderId.empty()) return send(e, reply, request, renderId, false);
        if (!e.plugin->m_hosted) return reply(mcp::ToolError("no synth is loaded: load_synth first, or give render_id"));
        const json renderArgs = listen::RenderArgs(args);
        const uint32_t id = e.id;
        try
        {
            Render(e, renderArgs, [this, id, reply, request, send](json result) {
                Entry* e = ById(id);
                if (!e) return reply(mcp::ToolError("the Chameleon instance is gone"));
                if (result.value("isError", false) || m_renders.empty()) return reply(result);
                send(*e, reply, request, m_renders.back().id, true);
            });
        }
        catch (const std::exception& ex)
        {
            reply(mcp::ToolError(ex.what()));
        }
    };

    // plugin "current": the slug of the hosted synth, from sample.cloud's list of synths
    const std::string plugin = ArgString(args, "plugin");
    if (Lower(plugin) != "current")
    {
        if (!plugin.empty()) request.filters.emplace_back("plugin", plugin);
        return withRender(e, reply, request);
    }
    if (!e.plugin->m_hosted) throw std::runtime_error("plugin \"current\" needs a loaded synth");
    WithProducts(e, reply, [request, withRender](Entry& e, Reply reply) mutable {
        std::vector<PluginProduct> products;
        e.plugin->Cloud().Read([&](const CloudSession::View& v) { products = v.products; });
        const PluginProduct* p = e.plugin->m_hosted ? ProductOfSynth(products, e.plugin->m_hosted->Desc()) : nullptr;
        if (!p) return reply(mcp::ToolError("the hosted synth has no presets on sample.cloud; leave plugin out or give another slug (list_cloud_synths)"));
        request.filters.emplace_back("plugin", p->slug);
        withRender(e, reply, request);
    });
}

void McpHub::LoadCloudPreset(Entry& e, const json& args, Reply reply)
{
    const std::string assetId = ArgString(args, "id");
    if (assetId.empty()) throw std::runtime_error("give id: a preset id from search_cloud_presets");
    WithProducts(e, reply, [this, assetId](Entry& e, Reply reply) {
        CloudSession& cloud = e.plugin->Cloud();
        CloudSession::Account account = CloudSession::Account::Checking;
        bool installing = false;
        cloud.Read([&](const CloudSession::View& v) {
            account = v.account;
            installing = v.installing;
        });
        if (account == CloudSession::Account::SignedOut || account == CloudSession::Account::SigningIn)
            throw std::runtime_error("the user is not signed in to sample.cloud: ask them to sign in in Chameleon's window (Settings > Account), "
                                     "since getting a preset adds it to their library");
        if (installing) throw std::runtime_error("Chameleon is getting another preset now; try again when it is done");

        // the preset's synth and title first, then the same download as a click in the editor
        auto client = cloud.Client();
        auto pending = std::make_shared<Pending>();
        std::thread([pending, client, assetId] {
            json value;
            std::string error;
            auto r = client->GetAsset(assetId);
            if (!r) error = "sample.cloud has no preset " + assetId + ": " + CloudSession::Describe(r.error());
            else if (r->kind != "preset") error = assetId + " is a " + r->kind + ", not a preset";
            else
            {
                const json preset = r->raw.contains("preset") && r->raw["preset"].is_object() ? r->raw["preset"] : json::object();
                const json plugin = preset.contains("plugin") && preset["plugin"].is_object() ? preset["plugin"] : json::object();
                value = {{"title", r->title}, {"slug", JStr(plugin, "slug")}, {"synth", JStr(plugin, "name")}};
            }
            std::lock_guard<std::mutex> lock(pending->mutex);
            pending->value = std::move(value);
            pending->error = std::move(error);
            pending->done = true;
        }).detach();

        const uint32_t id = e.id;
        const std::string before = e.plugin->m_preset.assetId;
        bool started = false, finished = false;
        Clock::time_point finishedAt{};
        json asset;
        Op op;
        op.instance = id;
        op.deadline = Clock::now() + std::chrono::minutes(3);
        op.reply = reply;
        op.step = [this, id, assetId, before, pending, started, finished, finishedAt, asset, reply](bool timedOut) mutable {
            Entry* e = ById(id);
            if (!e) return true;
            ChameleonPlugin& p = *e->plugin;
            if (!started)
            {
                std::lock_guard<std::mutex> lock(pending->mutex);
                if (!pending->done)
                {
                    if (timedOut) reply(mcp::ToolError("sample.cloud did not answer in time; try again"));
                    return timedOut;
                }
                if (!pending->error.empty())
                {
                    reply(mcp::ToolError(pending->error));
                    return true;
                }
                asset = pending->value;
                std::vector<PluginProduct> products;
                p.Cloud().Read([&](const CloudSession::View& v) { products = v.products; });
                const std::string slug = asset.value("slug", "");
                const auto product = std::find_if(products.begin(), products.end(), [&](const PluginProduct& x) { return x.slug == slug; });
                if (product != products.end() && MatchInstalled({*product}, PluginRegistry::Instance().Plugins(false)).empty())
                {
                    reply(mcp::ToolError(product->name + " is not installed on this computer, so its preset cannot load"));
                    return true;
                }
                p.Cloud().GetPreset(assetId, asset.value("title", ""), slug);
                started = true;
                return false;
            }
            bool installing = false, failed = false, terms = false, signIn = false;
            std::string message, termsUrl;
            p.Cloud().Read([&](const CloudSession::View& v) {
                installing = v.installing;
                failed = v.installFailed;
                terms = v.termsNeeded && v.termsAssetId == assetId;
                signIn = v.installNeedsSignIn;
                message = v.installMessage;
                termsUrl = v.termsUrl;
            });
            if (terms)
            {
                reply(mcp::ToolError("this preset needs the user to accept sample.cloud's terms (" + termsUrl +
                                     "): ask them to accept in Chameleon's window, where the question is shown; it loads after that"));
                return true;
            }
            if (failed)
            {
                reply(mcp::ToolError((message.empty() ? std::string("the download failed") : message) +
                                     (signIn ? " (ask the user to sign in to sample.cloud in Chameleon's window)" : "")));
                return true;
            }
            if (p.m_preset.assetId == assetId && (before != assetId || !installing))
            {
                json out = {{"loaded", asset.value("title", "")}, {"id", assetId}, {"page", CloudSession::AssetPageUrl(assetId)}};
                if (p.m_hosted) out["synth"] = SynthJson(p.m_hosted->Desc());
                out["note"] = "the user hears it in the DAW now; snapshot save before changing it";
                reply(Ok(out));
                return true;
            }
            if (installing)
            {
                if (timedOut) reply(mcp::ToolError("the download is taking long; it goes on, see get_status for the preset applied"));
                return timedOut;
            }
            // downloaded: the plugin applies it on its main thread; it says why when it cannot
            if (!finished)
            {
                finished = true;
                finishedAt = Clock::now();
            }
            if (Clock::now() - finishedAt > std::chrono::seconds(10) || timedOut)
            {
                reply(mcp::ToolError("the preset was downloaded but did not load" + (p.StatusText().empty() ? std::string() : ": " + p.StatusText())));
                return true;
            }
            return false;
        };
        m_ops.push_back(std::move(op));
    });
}

// ---------------------------------------------------------------------------- tool list

const char* McpHub::Instructions()
{
    return "SampleCloud Chameleon is an instrument plugin inside a DAW that hosts a synth (CLAP or VST3). These tools let you design "
           "sounds on that synth. render gives you the sound as numbers and pictures; if you can take audio input, read_render "
           "gives you the render's WAV to listen to as well.\n"
           "A good loop: get_status (which synth, which instance) -> snapshot save \"start\" -> list_parameters with a query "
           "(\"filter\", \"osc\", \"env\", \"lfo\") -> set_parameters -> render a note -> read the analysis and the spectrogram "
           "(and listen through read_render if you can) -> adjust. "
           "Change a few parameters at a time and render after each step, so you learn what each one does on this synth. "
           "Values are the synth's own: VST3 values are normalized 0..1, CLAP values are in each parameter's min..max; "
           "set_parameters also takes \"text\" (\"1200 Hz\", \"Saw\") where the synth parses it. Stepped parameters list their options. "
           "The user hears the same synth in the DAW: their project keeps your changes, and snapshot restore takes them back.\n"
           "Much of a patch is not in its parameters: modulation routes, wavetables, the patch name. describe_patch shows them "
           "where Chameleon has a profile of the synth (Vital, Odin 2, Surge XT), and edit_collection changes them. For other "
           "synths read the state with dump_state before you tell the user something cannot be done: it shows JSON and XML "
           "states as text. set_state_values changes values there, and export_state / import_state move the whole state "
           "(inline: true / text, without files).\n"
           "To start from an existing sound: search_cloud_presets finds presets on sample.cloud for the hosted synth (or any other), "
           "and load_cloud_preset loads one.\n"
           "The user's own uploads to sample.cloud: list_my_cloud_presets lists them, and set_cloud_preset_tags sets the title, "
           "description, category and tags of one (load_cloud_preset and render let you hear it first). upload_preset uploads the "
           "current sound when the user asks for it: public unless they want it private, and only once they confirmed it is theirs "
           "to share. To improve a preset that is there, do not upload a copy: upload_preset with its id puts the new sound in "
           "its place, on the same page. For a published preset everyone gets the new sound at once, so ask the user before that. "
           "Deleting a preset is the user's own step: right-click it on the Presets page. "
           "fill_upload_form writes the same fields into Chameleon's Upload page instead, for the user to check and upload: "
           "tags go in their own field there, not as hashtags in the description. get_status shows that form as it stands "
           "(upload_form, with what the user typed there) and how the last upload went (upload).\n"
           "Everything else Chameleon's window does is in these tools: never ask the user for control of the window, and do not look "
           "at it to check your work - read it back with get_status, describe_patch or render. The user's word in the chat is "
           "enough for upload_preset's rights. Only signing in to sample.cloud and accepting a preset's terms need the user in "
           "the window: the errors say when.";
}

json McpHub::Tools()
{
    // one entry: name, title, description, the input schema's properties and required fields, read-only or not
    auto tool = [](const char* name, const char* title, const char* description, const char* properties, json required, bool readOnly,
                   bool destructive = false) {
        json props = json::parse(properties);
        if (std::string(name) != "get_status" && std::string(name) != "list_synths")
            props["instance"] = json::parse(R"J({"type": "integer", "description": "Chameleon instance number from get_status; leave out for the default one"})J");
        json schema = {{"type", "object"}, {"properties", props}, {"additionalProperties", false}};
        if (!required.empty()) schema["required"] = required;
        json annotations = {{"title", title}, {"readOnlyHint", readOnly}, {"openWorldHint", false}};
        if (!readOnly) annotations["destructiveHint"] = destructive;
        return json{{"name", name}, {"title", title}, {"description", description}, {"inputSchema", schema}, {"annotations", annotations}};
    };
    json tools = json::array();
    tools.push_back(tool("get_status", "Chameleon status",
                         "The open Chameleon instances: which synth each hosts (name, vendor, CLAP or VST3), the preset applied, parameter "
                         "count, snapshots, which instance is the default; the Upload page's form as it stands (upload_form) and how the last "
                         "upload went (upload). Call this first.",
                         "{}", json::array(), true));
    tools.push_back(tool("list_synths", "Installed synths", "Synths (instruments) installed on this computer that Chameleon can host, with their formats.",
                         R"J({"query": {"type": "string", "description": "words that must be in the name or vendor"}})J", json::array(), true));
    tools.push_back(tool("load_synth", "Load a synth",
                         "Loads an installed synth into the instance in place of the current one (its sound is gone: save a snapshot first "
                         "if it matters).",
                         R"J({
                             "name": {"type": "string", "description": "synth name as list_synths gives it"},
                             "id": {"type": "string", "description": "or its CLAP id / VST3 class id"},
                             "format": {"type": "string", "enum": ["clap", "vst3"], "description": "when both are installed; default CLAP"}
                         })J",
                         json::array(), false, true));
    tools.push_back(tool("list_cloud_synths", "Synths with presets on sample.cloud",
                         "The synths sample.cloud has presets for, with how many and whether each is installed here (and as CLAP "
                         "or VST3), and which of them the instance hosts now.",
                         R"J({
                             "query": {"type": "string", "description": "words that must be in the name or vendor"},
                             "installed_only": {"type": "boolean"}
                         })J",
                         json::array(), true));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("search_cloud_presets", "Search presets on sample.cloud",
                         "Searches the presets on sample.cloud, the same catalog as Chameleon's Presets page: by default for the "
                         "hosted synth. Each result has an id for load_cloud_preset, its synth (and whether it is installed), "
                         "category, author, tags and its page. Without category the reply counts the presets per category; page "
                         "on with next_cursor.",
                         R"J({
                             "query": {"type": "string", "description": "words in the title, tags or description; leave out to list them all"},
                             "synth": {"type": "string", "description": "\"current\" (default: the hosted synth), \"installed\" (every installed synth with presets there), \"all\", or a slug or name from list_cloud_synths"},
                             "category": {"type": "string", "description": "e.g. \"Bass\", \"Leads\", \"Pads\""},
                             "limit": {"type": "integer", "minimum": 1, "maximum": 60, "description": "default 20"},
                             "cursor": {"type": "string", "description": "next_cursor of the previous page"}
                         })J",
                         json::array(), true));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("load_cloud_preset", "Load a preset from sample.cloud",
                         "Gets a preset from sample.cloud as a click on the Presets page does: it is added to the user's "
                         "sample.cloud library, downloaded and applied, loading its synth first when the instance hosts another "
                         "one (the current sound is gone: snapshot save first if it matters). The user must be signed in to "
                         "sample.cloud in Chameleon; a preset whose terms they have not accepted waits for them in Chameleon's window.",
                         R"J({"id": {"type": "string", "description": "a preset id from search_cloud_presets"}})J",
                         json::array({"id"}), false, true));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("list_my_cloud_presets", "The user's presets on sample.cloud",
                         "The presets the user uploaded to sample.cloud (from Chameleon's Upload page), newest first: id, title, "
                         "whether it is published or private, synth, category, tags, page. Also the categories a preset may have. "
                         "The user must be signed in to sample.cloud in Chameleon.",
                         R"J({"query": {"type": "string", "description": "words in the title or the synth's name"}})J",
                         json::array(), true));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("set_cloud_preset_tags", "Edit the user's preset: title, description, category, tags",
                         "Changes the title, the description, the category or the tags of one of the user's own uploaded presets on "
                         "sample.cloud (others' presets cannot be changed; upload_preset with id replaces the sound). tags replaces all of them; add_tags and remove_tags change the ones it has. Tags are "
                         "short lower-case words or phrases about the sound (\"warm\", \"evolving\", \"analog\", \"lo-fi\"), at most "
                         "10. The change shows on sample.cloud at once, for published presets to everyone.",
                         R"J({
                             "id": {"type": "string", "description": "a preset id from list_my_cloud_presets"},
                             "title": {"type": "string"},
                             "description": {"type": "string", "description": "in place of the old one; \"\" removes it"},
                             "category": {"type": "string", "description": "one of the categories list_my_cloud_presets gives, e.g. \"Pads\""},
                             "tags": {"type": "array", "items": {"type": "string"}, "description": "the new tags, in place of the old ones"},
                             "add_tags": {"type": "array", "items": {"type": "string"}},
                             "remove_tags": {"type": "array", "items": {"type": "string"}}
                         })J",
                         json::array({"id"}), false, false));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("upload_preset", "Upload the current sound to sample.cloud",
                         "Uploads the hosted synth's current sound to the user's sample.cloud profile, as Chameleon's Upload page "
                         "does: saves it as a preset file, renders a preview with the category's phrase (and the other renders "
                         "sample.cloud asks for) and uploads them; sample.cloud then checks the file. Public by default: it goes to "
                         "the catalog and the user's profile at once (public: false keeps it private until they publish it). Upload "
                         "only when the user asked for it, and set rights only after they confirmed in the chat that they made this preset or may share "
                         "it under the license. title, description and category default to what the synth says about the patch "
                         "(list_my_cloud_presets gives the categories); name it with set_preset_name first if it has no name. With id the "
                         "sound replaces the one of that preset of the user's instead of making another: its page, likes, license and "
                         "whether it is public stay, and title, description, category and tags stay too unless given. A published preset "
                         "changes for everyone at once: ask the user before you replace it. The "
                         "reply has the preset's id and page; it waits up to about 100 s, and status: true tells how the last upload "
                         "ended.",
                         R"J({
                             "id": {"type": "string", "description": "update this preset of the user's (list_my_cloud_presets) instead of making a new one; the synth must be the preset's, in the same format"},
                             "overwrite": {"type": "boolean", "description": "with id: replace it even if it changed on sample.cloud since it was loaded; only once the user agreed"},
                             "title": {"type": "string", "description": "default: the patch's name"},
                             "description": {"type": "string", "description": "a sentence or two about the sound; default: the patch's comment"},
                             "category": {"type": "string", "description": "one of the categories list_my_cloud_presets gives, e.g. \"Pads\"; default: the synth's own category where it matches one"},
                             "tags": {"type": "array", "items": {"type": "string"}, "description": "short lower-case words about the sound (\"warm\", \"evolving\"), at most 10"},
                             "license": {"type": "string", "description": "a license slug or title sample.cloud offers; default: its first"},
                             "public": {"type": "boolean", "description": "default true; false: only the user sees it"},
                             "author": {"type": "string", "description": "the credit, only for a user who has none on sample.cloud yet (it is saved to the account); ask them"},
                             "rights": {"type": "boolean", "description": "true: the user confirmed they made this preset or may share it under the license"},
                             "status": {"type": "boolean", "description": "true: only tell how the last upload went, upload nothing"}
                         })J",
                         json::array(), false, false));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("fill_upload_form", "Fill in the upload form for the user",
                         "Writes title, category, tags, description, license and public into Chameleon's Upload page for the current "
                         "sound and opens it (or it opens so when the user opens the window), without uploading: the user reads it, "
                         "confirms the rights and clicks Upload. Use it when the user wants to check before uploading, and to give "
                         "tags their own field rather than hashtags in the description. Fields left out are what the form starts "
                         "with (the patch's name, comment and category); public defaults to true. Category and license are checked "
                         "against sample.cloud's (list_my_cloud_presets gives the categories). With id the form is set to update that "
                         "preset of the user's, and starts from what the preset has.",
                         R"J({
                             "id": {"type": "string", "description": "update this preset of the user's instead of making a new one"},
                             "overwrite": {"type": "boolean", "description": "with id: even if it changed on sample.cloud since it was loaded"},
                             "title": {"type": "string"},
                             "description": {"type": "string", "description": "a sentence or two about the sound and how to play it"},
                             "category": {"type": "string", "description": "one of the categories list_my_cloud_presets gives, e.g. \"Bass\""},
                             "tags": {"type": "array", "items": {"type": "string"}, "description": "short lower-case words about the sound (\"warm\", \"evolving\"), at most 10"},
                             "license": {"type": "string", "description": "a license slug or title sample.cloud offers"},
                             "public": {"type": "boolean", "description": "default true"},
                             "author": {"type": "string", "description": "the credit, only for a user who has none on sample.cloud yet"}
                         })J",
                         json::array(), false, false));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("list_parameters", "List synth parameters",
                         "The hosted synth's automatable parameters with their current values: id, name, value, text (as the synth shows "
                         "it), min, max, default; stepped ones (waveforms, modes) list their options. Synths have hundreds: filter with "
                         "query, page with offset and limit, or ask for changed_only (values not at their default) to see what makes the "
                         "current sound.",
                         R"J({
                             "query": {"type": "string", "description": "words that must all be in the name, e.g. \"filter cutoff\""},
                             "changed_only": {"type": "boolean", "description": "only parameters not at their default"},
                             "offset": {"type": "integer", "minimum": 0},
                             "limit": {"type": "integer", "minimum": 1, "maximum": 1000, "description": "default 150"}
                         })J",
                         json::array(), true));
    tools.push_back(tool("set_parameters", "Set synth parameters",
                         "Sets parameters of the hosted synth (the user hears it in the DAW, and the project keeps it). Each change names "
                         "the parameter by id (or exact name) and gives a value in the units list_parameters shows (VST3 0..1, CLAP "
                         "min..max) or a text the synth parses. Values are clamped to the range and snapped to steps. Returns the values "
                         "the synth now has.",
                         R"J({
                             "changes": {
                                 "type": "array", "minItems": 1, "maxItems": 256,
                                 "items": {
                                     "type": "object",
                                     "properties": {
                                         "id": {"type": "integer"},
                                         "name": {"type": "string"},
                                         "value": {"type": "number"},
                                         "text": {"type": "string"}
                                     }
                                 }
                             }
                         })J",
                         json::array({"changes"}), false));
    tools.push_back(tool("render", "Render notes and analyze",
                         "Plays notes on a second instance of the synth with the current sound (the DAW is not disturbed) and returns: a "
                         "render_id, a JSON analysis (level, stereo, envelope: attack/decay/sustain/release; spectrum of the first note: "
                         "fundamental and its pitch error in cents, harmonics 1..16 in dB, odd/even balance, centroid and rolloff "
                         "(brightness), flatness (0 tonal .. 1 noise), energy per band, strongest peaks; brightness over time), a "
                         "spectrogram picture, a spectrum picture of the first note, and the WAV as a file path and an MCP resource "
                         "(uri; read_render gives its samples). Default: one C3 held 1.5 s. The render instance is reset before each "
                         "render (no voices or effect tails left). Changes for this render only, the synth keeps its sound: snapshot, "
                         "preset, assets, bypass (effects off, one oscillator alone), state_values, overrides. compare_to an earlier "
                         "render tells how far apart they are; render the same thing twice to see the synth's own randomness.",
                         R"J({
                             "notes": {
                                 "type": "array", "maxItems": 128,
                                 "description": "what to play; everything must end within 20 s",
                                 "items": {
                                     "oneOf": [
                                         {"type": "string", "description": "a note name: C3, F#2, Bb4 (C4 = MIDI 60)"},
                                         {"type": "integer", "minimum": 0, "maximum": 127},
                                         {
                                             "type": "object",
                                             "properties": {
                                                 "note": {"description": "note name (C3, F#2; C4 = MIDI 60) or MIDI number"},
                                                 "start": {"type": "number", "description": "seconds from the start; default 0"},
                                                 "length": {"type": "number", "description": "seconds held; default 1"},
                                                 "velocity": {"type": "integer", "minimum": 1, "maximum": 127, "description": "default 100"}
                                             },
                                             "required": ["note"]
                                         }
                                     ]
                                 }
                             },
                             "phrase": {"type": "string",
                                        "description": "instead of notes: a preview phrase as sample.cloud plays it (120 BPM): arp-chord, chord, bass, hits, or note (one note held 3 s, the timbre alone); sample.cloud may add phrases, and an unknown name is answered with the list"},
                             "root": {"description": "the phrase's root note; default C3"},
                             "tail_max_s": {"type": "number", "minimum": 0, "maximum": 8,
                                            "description": "release tail kept after the last note-off, until silence; default 2"},
                             "images": {"type": "array", "items": {"type": "string", "enum": ["spectrogram", "spectrum"]},
                                        "description": "pictures to return; default both, [] for none"},
                             "label": {"type": "string"},
                             "snapshot": {"type": "string", "description": "start from this snapshot instead of the current sound"},
                             "preset": {"type": "string", "description": "a library id from list_assets kind presets: render that preset instead"},
                             "assets": {"type": "array", "items": {"type": "object"}, "description": "[{kind, slot, library_id | generate}] for this render only, as set_asset takes them"},
                             "bypass": {"type": "array", "items": {"type": "string"}, "description": "the profile's groups to switch off for this render: effects, reverb, osc_2, ..."},
                             "state_values": {"type": "object", "description": "path -> value in the synth's state for this render only (dump_state paths)"},
                             "overrides": {"type": "array", "items": {"type": "object"}, "description": "[{id or name, value or text}]: parameters for this render only"},
                             "fresh_instance": {"type": "boolean", "description": "a new render instance: nothing left from earlier renders, the synth's start-up randomness"},
                             "compare_to": {"type": "string", "description": "a render_id: adds how this render differs from it"}
                         })J",
                         json::array(), true));
    tools.push_back(tool("render_batch", "Render several variations alike",
                         "Renders up to 16 variations with the same notes, one after another, and returns a table: each item's "
                         "render_id, analysis and, with baseline, how it differs from that item. An item is {} (the current sound) or "
                         "takes render's changes: snapshot, preset (a library preset), assets, bypass, state_values, overrides, "
                         "fresh_instance, label. For A/B of snapshots, layers alone, effects on and off, a bank of presets. No pictures "
                         "unless images asks.",
                         R"J({
                             "notes": {
                                 "type": "array", "maxItems": 128,
                                 "description": "what to play; everything must end within 20 s",
                                 "items": {
                                     "oneOf": [
                                         {"type": "string", "description": "a note name: C3, F#2, Bb4 (C4 = MIDI 60)"},
                                         {"type": "integer", "minimum": 0, "maximum": 127},
                                         {
                                             "type": "object",
                                             "properties": {
                                                 "note": {"description": "note name (C3, F#2; C4 = MIDI 60) or MIDI number"},
                                                 "start": {"type": "number", "description": "seconds from the start; default 0"},
                                                 "length": {"type": "number", "description": "seconds held; default 1"},
                                                 "velocity": {"type": "integer", "minimum": 1, "maximum": 127, "description": "default 100"}
                                             },
                                             "required": ["note"]
                                         }
                                     ]
                                 }
                             },
                             "phrase": {"type": "string",
                                        "description": "instead of notes: a preview phrase as sample.cloud plays it (120 BPM): arp-chord, chord, bass, hits, or note (one note held 3 s, the timbre alone); sample.cloud may add phrases, and an unknown name is answered with the list"},
                             "root": {"description": "the phrase's root note; default C3"},
                             "tail_max_s": {"type": "number", "minimum": 0, "maximum": 8,
                                            "description": "release tail kept after the last note-off, until silence; default 2"},
                             "images": {"type": "array", "items": {"type": "string", "enum": ["spectrogram", "spectrum"]},
                                        "description": "pictures to return; default both, [] for none"},
                             "items": {"type": "array", "minItems": 1, "maxItems": 16, "items": {"type": "object"}},
                             "baseline": {"type": "integer", "minimum": 0, "description": "the item the others are compared to"}
                         })J",
                         json::array({"items"}), true));
    tools.push_back(tool("read_render", "Get a render's audio",
                         "A render's WAV as an embedded MCP resource (audio/wav, base64), to listen to if you take audio input, with "
                         "its sample rate, channels and frames: "
                         "the samples as rendered, not normalized. A window by start_s and end_s; s16 or mono for smaller files. "
                         "The same files are MCP resources (chameleon://renders/<id>.wav) for clients that read resources.",
                         R"J({
                             "render_id": {"type": "string"},
                             "format": {"type": "string", "enum": ["f32", "s16"], "description": "f32 (default): 32-bit float as rendered; s16: 16-bit PCM"},
                             "channels": {"type": "string", "enum": ["stereo", "mono"]},
                             "start_s": {"type": "number", "minimum": 0},
                             "end_s": {"type": "number", "minimum": 0}
                         })J",
                         json::array({"render_id"}), true));
    tools.push_back(tool("compare_renders", "Compare two renders",
                         "How a render differs from a reference: the difference's level in dB against the reference, correlation, level "
                         "change, the largest sample difference, and the analysis numbers side by side. Two renders of the same patch "
                         "show how much the synth varies on its own (free-running phase, random modulation).",
                         R"J({
                             "reference": {"type": "string", "description": "render_id"},
                             "render_id": {"type": "string"}
                         })J",
                         json::array({"reference", "render_id"}), true));
    tools.push_back(tool("listen", "Hear a render through sample.cloud",
                         "What a render sounds like to sample.cloud's CLAP model (POST /v1/audio/analyze): the instruments, genres, moods "
                         "and attributes of the nearest catalog sounds, with how many of them vote for each term, and the most similar "
                         "sounds and presets (title, kind, synth or pack, similarity, page). The tags are hints from neighbours, not a "
                         "verdict. Without render_id it renders the current sound first. Each catalog preset has two CLAP vectors: its "
                         "preview phrase and one long note. By default (no render_id, notes or phrase) listen renders phrase note at "
                         "C3 and compares with the presets' notes (compare \"note\"): the timbre alone, on equal terms, the best "
                         "first look. To compare with how the catalog plays them, give the phrase of the sound's category (compare "
                         "\"preview\" then): Bass -> phrase bass, root C3; Pads, Atmospheres, Arps & Sequences -> chord C3; Drones -> "
                         "chord C2; Drums -> hits C2; SFX -> chord C4; Leads, Chimes, Chiptune -> arp-chord C4; anything else -> "
                         "arp-chord C3. Your own notes (or a render_id) compare with \"preview\", which suits loops and one-shots, not "
                         "preset previews. The tags always come from the previews. Use kind \"preset\" and plugin \"current\" to find "
                         "catalog presets for this synth that sound like it. The sound is "
                         "sent as 48 kHz mono, its first 30 s; sample.cloud keeps nothing. Needs the user signed in.",
                         R"J({
                             "render_id": {"type": "string", "description": "a render to send; leave out to render the current sound first"},
                             "notes": {"type": "array", "description": "without render_id: what to play, as in render; compares well with loops and one-shots, not with preset previews"},
                             "phrase": {"type": "string", "description": "without render_id: the preview phrase for the sound's category (see above); default note, one long note"},
                             "root": {"description": "the phrase's root note; default C3"},
                             "tail_max_s": {"type": "number", "minimum": 0, "maximum": 8},
                             "snapshot": {"type": "string", "description": "without render_id: render this snapshot instead of the current sound"},
                             "compare": {"type": "string", "enum": ["note", "preview"], "description": "what similar searches: the catalog presets' long notes (note, presets only) or every sound's preview; default note for listen's own note render, preview otherwise"},
                             "similar": {"type": "integer", "minimum": 0, "maximum": 50, "description": "how many similar sounds; default 10, 0 for tags only"},
                             "kind": {"type": "string", "description": "only similar items of this kind: preset, sample, program, loop..."},
                             "plugin": {"type": "string", "description": "only presets for this synth: a slug from list_cloud_synths, or \"current\" for the hosted one"},
                             "instrument": {"type": "string", "description": "only similar sounds with this instrument term (drums/kick, keys/piano)"},
                             "pack": {"type": "string", "description": "only similar sounds from this pack (slug or id)"},
                             "include_embedding": {"type": "boolean", "description": "add the 512-number CLAP vector"},
                             "raw": {"type": "boolean", "description": "add sample.cloud's whole answer as it came"}
                         })J",
                         json::array(), true));
    tools.back()["annotations"]["openWorldHint"] = true;
    tools.push_back(tool("set_preset_name", "Name the preset",
                         "Names the current sound: the preset title Chameleon shows and saves with the project, which the upload "
                         "form starts from, and the synth's own patch name where its state keeps one (Vital and other synths with "
                         "JSON or XML state). Give the sound a short descriptive name once it is designed.",
                         R"J({
                             "name": {"type": "string", "minLength": 1, "maxLength": 100, "description": "e.g. \"Glassy Pluck\""}
                         })J",
                         json::array({"name"}), false));
    tools.push_back(tool("describe_patch", "Describe the patch",
                         "What the synth's own state holds beyond its parameters, as Chameleon's profile of the synth reads it: the "
                         "patch name and other fields, and collections such as the modulation matrix (each used slot's source, "
                         "destination and amount). Vocabularies list the values a field takes (sources, destinations). Synths "
                         "without a profile say so; their parameters are still in list_parameters.",
                         R"J({
                             "vocabularies": {"type": "boolean", "description": "list the allowed values of each vocabulary"},
                             "vocabulary_query": {"type": "string", "description": "only vocabulary values containing this, e.g. \"filter\""},
                             "include_free": {"type": "boolean", "description": "free slots too"}
                         })J",
                         json::array(), true));
    tools.push_back(tool("edit_collection", "Edit the patch structure",
                         "Changes one item of a collection describe_patch shows, such as a modulation connection: sets its fields "
                         "(by vocabulary name, e.g. source \"lfo_1\", destination \"filter_1_cutoff\", amount 0.3) or clears it. "
                         "Without index it uses the first free slot; in a collection without slots (Surge XT's routes) it adds an "
                         "item, and clear with index removes one. Chameleon reloads the synth with the change and checks it kept it.",
                         R"J({
                             "collection": {"type": "string", "description": "e.g. \"modulations\""},
                             "index": {"type": "integer", "minimum": 0, "description": "the slot or item; leave out for the first free slot or a new item"},
                             "set": {"type": "object", "description": "field -> value, fields as describe_patch lists them"},
                             "clear": {"type": "boolean", "description": "free the slot (before set, if both)"}
                         })J",
                         json::array({"collection"}), false));
    tools.push_back(tool("list_assets", "List wavetables and other assets",
                         "Assets are parts of the patch replaced whole, such as Vital's oscillator wavetables. Without kind: "
                         "the kinds and what each slot holds now. With kind: the library (the synth's own files and the assets "
                         "inside installed presets), filtered by query, each with the id set_asset takes.",
                         R"J({
                             "kind": {"type": "string", "description": "e.g. \"wavetables\""},
                             "query": {"type": "string", "description": "part of a name or file path"},
                             "limit": {"type": "integer", "minimum": 1, "maximum": 1000, "description": "default 100"},
                             "offset": {"type": "integer", "minimum": 0}
                         })J",
                         json::array(), true));
    tools.push_back(tool("set_asset", "Load or make a wavetable",
                         "Puts an asset into a slot (a wavetable into osc_1, osc_2 or osc_3 in Vital): one from the library by "
                         "library_id, or one made from frames with generate. generate: {name, frames: [...], morph: smooth | "
                         "crossfade | step}; each frame is {harmonics: [amplitude of harmonic 1, 2, 3, ...], phases_deg?: [...]}, "
                         "{shape: sine | saw | square | triangle | pulse, width?: 0..1} or {samples: [one cycle]}, with an optional "
                         "position (0..256); frames without one spread evenly. Each frame is normalized. The oscillator morphs "
                         "between frames as its wave frame parameter moves. Chameleon reloads the synth and checks it kept the asset.",
                         R"J({
                             "kind": {"type": "string", "description": "e.g. \"wavetables\""},
                             "slot": {"type": "string", "description": "e.g. \"osc_1\""},
                             "library_id": {"type": "string"},
                             "generate": {"type": "object"}
                         })J",
                         json::array({"kind", "slot"}), false));
    tools.push_back(tool("read_asset", "Read a wavetable",
                         "An asset's contents in readable form: for each wavetable frame its position, the amplitudes and phases of "
                         "its harmonics (the form set_asset's generate takes back), its shape at a few points, peak, RMS and DC. "
                         "From a slot or from the library.",
                         R"J({
                             "kind": {"type": "string", "description": "e.g. \"wavetables\""},
                             "slot": {"type": "string", "description": "e.g. \"osc_1\""},
                             "library_id": {"type": "string", "description": "instead of slot"},
                             "frames": {"type": "array", "items": {"type": "integer"}, "description": "keyframe indexes; default all (up to 64)"},
                             "harmonics": {"type": "integer", "minimum": 0, "maximum": 256, "description": "default 16"},
                             "points": {"type": "integer", "minimum": 0, "maximum": 256, "description": "default 32"}
                         })J",
                         json::array({"kind"}), true));
    tools.push_back(tool("dump_state", "Show the synth's state",
                         "The synth's own state decoded as JSON or XML text (JUCE synths' XML, Surge XT's patch XML) or a u-he patch's "
                         ".h2p text, or the part at path (a JSON Pointer such as /settings/lfos, an XML element such as "
                         "a_filter1_cutoff with what it holds, a u-he section such as VCF0, @Meta, or # for the header lines). "
                         "Strings over 200 characters (base64 waveforms, audio) show shortened unless full_strings. A state that is "
                         "neither (or raw: true) shows as bytes, a window at offset. For finding where a synth keeps something; "
                         "export_state gives all of it.",
                         R"J({
                             "path": {"type": "string"},
                             "max_chars": {"type": "integer", "minimum": 100, "maximum": 200000, "description": "default 20000"},
                             "full_strings": {"type": "boolean"},
                             "raw": {"type": "boolean", "description": "the bytes, even when the state decodes"},
                             "offset": {"type": "integer", "minimum": 0},
                             "length": {"type": "integer", "minimum": 1, "maximum": 65536, "description": "default 1024"},
                             "encoding": {"type": "string", "enum": ["auto", "text", "hex", "base64"], "description": "auto: text when the bytes are text, else hex"}
                         })J",
                         json::array(), true));
    tools.push_back(tool("set_state_values", "Change values in the synth's state",
                         "Sets values at paths of the synth's own state as dump_state shows them (JSON Pointers, XML "
                         "element@attribute, or for u-he SECTION/key, #pgm and @Author), for anything no profile covers. Only values that are there change. Chameleon reloads "
                         "the synth and checks it kept each value; otherwise the state goes back as it was.",
                         R"J({
                             "values": {"type": "object", "description": "path -> value, e.g. {\"/settings/osc_1_level\": 0.5}"}
                         })J",
                         json::array({"values"}), false));
    tools.push_back(tool("export_state", "Get the synth's whole state",
                         "The synth's whole state, to read or edit with your own tools: JSON and XML as text (JUCE synths and Surge "
                         "XT give their XML without the binary wrapping, u-he synths their .h2p text), other states as their bytes. Written to a file in "
                         "Chameleon's exchange folder, or with inline: true returned in the reply (text, or base64 for binary), for "
                         "clients that cannot read that folder. own: the synth's own state (default); plugin: the state as the "
                         "plugin format stores it.",
                         R"J({
                             "file": {"type": "string", "description": "a file name; default: synth and time"},
                             "inline": {"type": "boolean", "description": "return the state in the reply instead of writing a file"},
                             "what": {"type": "string", "enum": ["own", "plugin"]}
                         })J",
                         json::array(), false));
    tools.push_back(tool("import_state", "Load a whole state into the synth",
                         "Loads a whole state into the synth: from a file in the exchange folder (export_state's, edited, or one you "
                         "wrote there), or given in the call as text (JSON or XML, as export_state returns it) or base64, for clients "
                         "that cannot write files there. XML gets the wrapping the synth expects back (the JUCE block header; for "
                         "Surge XT its header and the wavetables of the current state), u-he .h2p text its length header. If the synth refuses it, its state goes back "
                         "as it was. Take a snapshot first to compare. To change a few values, set_state_values or edit_collection "
                         "send far less.",
                         R"J({
                             "file": {"type": "string", "description": "a name in the exchange folder, or a full path inside it"},
                             "text": {"type": "string", "description": "instead of file: the state as text (JSON, XML or u-he .h2p)"},
                             "base64": {"type": "string", "description": "instead of file: the state's bytes"},
                             "what": {"type": "string", "enum": ["own", "plugin"]},
                             "force": {"type": "boolean", "description": "load a state that does not look like this synth's, or whose values changed their types"}
                         })J",
                         json::array(), false));
    tools.push_back(tool("snapshot", "Synth snapshots",
                         "Saves the synth's whole current sound under a name, restores it, deletes it, or lists them: for A/B comparisons "
                         "and to get back to where you started. Kept while the DAW runs (not saved with the project).",
                         R"J({
                             "action": {"type": "string", "enum": ["save", "restore", "delete", "list"]},
                             "name": {"type": "string"}
                         })J",
                         json::array({"action"}), false));
    return tools;
}

} // namespace scc
