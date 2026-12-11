#include "mcp_hub.h"

#include "chameleon_plugin.h"
#include "cloud_session.h"
#include "host/sound_analysis.h"
#include "mcp_server.h"
#include "plugin_info.h"
#include "plugin_registry.h"
#include "settings.h"
#include "synth_profile.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace scc
{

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

json Ok(const json& value) { return {{"content", json::array({mcp::TextContent(value.dump(-1, ' ', false, json::error_handler_t::replace))})}, {"isError", false}}; }

std::string PluginKey(const host::PluginDesc& d) { return std::string(host::FormatName(d.format)) + "|" + d.path + "|" + d.id; }

json SynthJson(const host::PluginDesc& d)
{
    return {{"name", d.name}, {"vendor", d.vendor}, {"version", d.version}, {"format", host::FormatName(d.format)}, {"id", d.id}};
}

double Snap(const host::ParamInfo& p, double v)
{
    v = std::clamp(v, std::min(p.min, p.max), std::max(p.min, p.max));
    if (p.steps > 0 && p.max > p.min) v = p.min + std::round((v - p.min) / (p.max - p.min) * p.steps) * (p.max - p.min) / p.steps;
    return v;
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

/// Synth profiles: the built-in ones, and files in this folder (same id: the file wins)
std::string ProfilesFolder() { return (std::filesystem::u8path(CloudSession::DataFolder()) / "profiles").u8string(); }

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
        if (!e->plugin->m_hosted) return reply(mcp::ToolError("no synth is loaded in instance " + std::to_string(e->id) + ": load_synth first"));
        if (name == "list_parameters") return reply(Ok(ListParameters(*e, args)));
        if (name == "set_parameters") return SetParameters(*e, args, reply);
        if (name == "render") return Render(*e, args, reply);
        if (name == "snapshot") return reply(Ok(Snapshot(*e, args)));
        if (name == "set_preset_name") return reply(Ok(SetPresetName(*e, args)));
        if (name == "describe_patch") return reply(Ok(DescribePatch(*e, args)));
        if (name == "edit_collection") return reply(Ok(EditCollection(*e, args)));
        if (name == "dump_state") return reply(Ok(DumpState(*e, args)));
        if (name == "list_assets") return reply(Ok(ListAssets(*e, args)));
        if (name == "set_asset") return reply(Ok(SetAsset(*e, args)));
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
        json snaps = json::array();
        for (auto& [name, bytes] : e->snapshots) snaps.push_back(name);
        i["snapshots"] = snaps;
        instances.push_back(i);
    }
    return {{"chameleon_version", SCC_VERSION}, {"instances", instances}};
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
            if (!p.m_hosted->ParamFromText(info.id, c["text"].get<std::string>(), v))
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
        if (p.m_hostParams) p.m_hostParams->request_flush(p.m_host);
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
                          ": only its parameters (list_parameters) are known. dump_state shows its decoded state when it is JSON or JUCE XML."},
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

json McpHub::EditCollection(Entry& e, const json& args)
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
    if (!scc::EditCollection(*s.profile, *s.doc, edit, index, error)) throw std::runtime_error(error);

    // into the synth, then read back: a synth may refuse a value or move a connection to another slot
    std::vector<uint8_t> before, check;
    if (!p.m_hosted->SaveState(before)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    if (!p.m_hosted->LoadOwnState(s.doc->Encode())) throw std::runtime_error(p.m_hosted->Desc().name + " did not take the changed state");
    std::unique_ptr<PatchDoc> after;
    if (p.m_hosted->SaveOwnState(check)) after = DecodePatch(s.profile->j.value("container", ""), check, error);
    int found = -1;
    if (after)
    {
        if (ItemMatches(*s.profile, *after, edit, index)) found = index;
        else if (!edit.set.empty())
            for (int i = 0; i < 4096 && found < 0; ++i)
            {
                if (ReadItem(*s.profile, *after, edit.collection, i).is_null()) break;
                if (ItemMatches(*s.profile, *after, edit, i)) found = i;
            }
    }
    if (found < 0)
    {
        p.m_hosted->LoadState(before);
        throw std::runtime_error(p.m_hosted->Desc().name + " did not keep the change; its state is back as it was");
    }
    e.touched.clear();
    p.m_hostedParamsChanged.fetch_or(1);
    p.MarkDirty();
    return {{"instance", e.id}, {"collection", edit.collection}, {"index", found}, {"item", ReadItem(*s.profile, *after, edit.collection, found)}};
}

json McpHub::ListAssets(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    ProfiledState s = Profiled(p);
    if (!s.profile) throw std::runtime_error("Chameleon has no profile for " + p.m_hosted->Desc().name);
    const std::string kind = ArgString(args, "kind");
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

json McpHub::SetAsset(Entry& e, const json& args)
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
    std::vector<uint8_t> before, check;
    if (!p.m_hosted->SaveState(before)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    if (!p.m_hosted->LoadOwnState(s.doc->Encode())) throw std::runtime_error(p.m_hosted->Desc().name + " did not take the changed state");
    json now;
    if (p.m_hosted->SaveOwnState(check))
        if (auto after = DecodePatch(s.profile->j.value("container", ""), check, error))
        {
            const json slots = scc::DescribeAssets(*s.profile, *after);
            if (slots.contains(kind)) now = slots[kind]["slots"][slotName];
        }
    if (now.is_null() || now.value("name", json()) != want.value("name", json()) || now.value("keyframes", json()) != want.value("keyframes", json()))
    {
        p.m_hosted->LoadState(before);
        throw std::runtime_error(p.m_hosted->Desc().name + " did not keep the " + kind + " change; its state is back as it was");
    }
    e.touched.clear();
    p.m_hostedParamsChanged.fetch_or(1);
    p.MarkDirty();
    return {{"instance", e.id}, {"kind", kind}, {"slot", slotName}, {"now", now}};
}

json McpHub::DumpState(Entry& e, const json& args)
{
    ChameleonPlugin& p = *e.plugin;
    std::vector<SynthProfile> profiles = LoadProfiles(ProfilesFolder());
    const SynthProfile* profile = MatchProfile(profiles, p.m_hosted->Desc());
    std::vector<uint8_t> own;
    if (!p.m_hosted->SaveOwnState(own)) throw std::runtime_error(p.m_hosted->Desc().name + " did not save its state");
    std::string error;
    auto doc = DecodePatch(profile ? profile->j.value("container", "") : std::string(), own, error);
    if (!doc) throw std::runtime_error(error + " (" + std::to_string(own.size()) + " bytes)");
    const int maxChars = std::clamp(ArgInt(args, "max_chars", 20000), 100, 200000);
    return {{"instance", e.id},
            {"container", doc->Container()},
            {"profile", profile ? json(profile->id) : json(nullptr)},
            {"bytes", own.size()},
            {"text", doc->Dump(ArgString(args, "path"), size_t(maxChars))}};
}

// ---------------------------------------------------------------------------- render

void McpHub::Render(Entry& e, const json& args, Reply reply)
{
    std::vector<host::Note> notes;
    const std::string phrase = ArgString(args, "phrase");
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
        if (!host::IsPreviewPhrase(phrase)) throw std::runtime_error("\"phrase\" is arp-chord, chord, bass or hits");
        int root = 48;
        if (args.contains("root")) root = NoteArg(args["root"]);
        notes = host::PhraseNotes(phrase, root);
    }
    else
        notes.push_back({0.0, 1.5, 48, 100});
    double end = 0;
    for (const auto& n : notes) end = std::max(end, n.start + n.length);
    if (end > kMaxNotesEnd) throw std::runtime_error("the notes must end within 20 s");
    const double tail = std::clamp(ArgDouble(args, "tail_max_s", 2.0), 0.0, kMaxTail);
    bool spectrogram = true, spectrum = true;
    if (args.contains("images") && args["images"].is_array())
    {
        spectrogram = spectrum = false;
        for (const auto& i : args["images"])
        {
            spectrogram |= i == "spectrogram";
            spectrum |= i == "spectrum";
        }
    }

    // the model's latest values first reach the live synth; then a second instance renders
    AfterApplied(e, reply, [this, id = e.id, notes, tail, spectrogram, spectrum](bool, Reply reply) {
        Entry* e = ById(id);
        if (!e || !e->plugin->m_hosted) return reply(mcp::ToolError("the synth went away"));
        Op op;
        op.instance = id;
        op.deadline = Clock::now() + std::chrono::seconds(100);
        op.reply = reply;
        bool started = false;
        op.step = [this, id, notes, tail, spectrogram, spectrum, started, reply](bool timedOut) mutable {
            Entry* e = ById(id);
            if (!e) return true;
            if (!started)
            {
                if (timedOut)
                {
                    reply(mcp::ToolError("another render of this instance took too long"));
                    return true;
                }
                if (e->renderer && e->renderer->busy) return false; // the one before is still going
                std::string error;
                if (!StartRender(*e, notes, tail, spectrogram, spectrum, error))
                {
                    reply(mcp::ToolError(error));
                    return true;
                }
                started = true;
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
                    reply(mcp::ToolError("the render took too long"));
                    return true;
                }
                r.plugin->Idle();
                return false;
            }
            if (r.thread.joinable()) r.thread.join();
            r.busy = false;
            reply(std::move(r.result));
            r.result = {};
            return true;
        };
        m_ops.push_back(std::move(op));
    });
}

bool McpHub::StartRender(Entry& e, const std::vector<host::Note>& notes, double tailMax, bool spectrogram, bool spectrum, std::string& error)
{
    ChameleonPlugin& p = *e.plugin;
    const host::PluginDesc desc = p.m_hosted->Desc();
    std::vector<uint8_t> state;
    if (!p.m_hosted->SaveState(state))
    {
        error = desc.name + " did not save its state for the render";
        return false;
    }
    // the parameters the model set, as the live synth has them now
    std::vector<host::ParamChange> overrides;
    if (e.touchedFor == p.m_hosted.get() && e.touchedPreset == p.m_preset.path)
        for (uint32_t id : e.touched)
        {
            double v = 0.0;
            if (p.m_hosted->GetParamValue(id, v)) overrides.push_back({0, id, v});
        }

    if (!e.renderer) e.renderer = std::make_unique<Renderer>();
    Renderer& r = *e.renderer;
    if (r.thread.joinable()) r.thread.join();
    if (r.plugin && r.key != PluginKey(desc))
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
        r.plugin->Deactivate(); // a clean start: no voices of the last render
    if (!r.plugin->Activate(kRate, 1, kBlock))
    {
        r.plugin.reset();
        error = "a second instance of " + desc.name + " would not start";
        return false;
    }
    if (!r.plugin->LoadState(state))
    {
        error = "a second instance of " + desc.name + " did not take the state";
        return false;
    }

    std::error_code ec;
    const auto dir = std::filesystem::u8path(CloudSession::DataFolder()) / "mcp";
    std::filesystem::create_directories(dir, ec);
    const std::string wavPath = (dir / ("render-" + std::to_string(e.id) + "-" + std::to_string(e.renders++ % 8) + ".wav")).u8string();

    r.busy = true;
    r.finished = false;
    r.cancel = false;
    r.result = {};
    r.thread = std::thread([&r, notes, tailMax, spectrogram, spectrum, overrides, wavPath, id = e.id, synth = desc.name] {
        host::HostedPlugin& plugin = *r.plugin;
        plugin.StartProcessing();
        // the state settles in a few silent blocks (some synths apply it on another thread); the
        // model's values go in at the start and again at the end of them
        std::vector<float> l(kBlock), rr(kBlock);
        for (int i = 0; i < 20 && !r.cancel; ++i)
        {
            host::ProcessBlock b;
            b.frames = kBlock;
            b.out[0] = l.data();
            b.out[1] = rr.data();
            if (i == 0 || i == 19)
            {
                b.params = overrides.data();
                b.paramCount = uint32_t(overrides.size());
            }
            plugin.Process(b);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        host::PhraseResult res;
        if (!r.cancel) res = host::RenderNotes(plugin, notes, kRate, kBlock, {}, &r.cancel, tailMax);
        plugin.StopProcessing();
        if (r.cancel)
        {
            r.finished = true;
            return;
        }

        json played = json::array();
        for (const auto& n : notes)
            played.push_back({{"note", host::NoteName(n.note)}, {"midi", n.note}, {"start", n.start}, {"length", n.length}, {"velocity", n.velocity}});
        {
            const auto wav = host::WavFloat32(res.l, res.r, kRate);
            std::ofstream f(std::filesystem::u8path(wavPath), std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(wav.data()), std::streamsize(wav.size()));
        }
        json info = {{"instance", id},
                     {"synth", synth},
                     {"sample_rate", kRate},
                     {"played", played},
                     {"tail_cut_with_fade", res.faded},
                     {"wav", wavPath},
                     {"analysis", host::AnalyzeSound(res.l, res.r, kRate, notes)}};
        if (res.nonFinite) info["non_finite_samples"] = res.nonFinite;
        json content = json::array({mcp::TextContent(info.dump(-1, ' ', false, json::error_handler_t::replace))});
        const bool silent = res.peak < host::kPreviewSilentPeak;
        if (!silent && spectrogram)
        {
            content.push_back(mcp::TextContent("Spectrogram: time to the right, log frequency up (20 Hz at the bottom, 20 kHz at the top; faint lines at "
                                               "C1..C9), level as color from black (90 dB down) through purple and orange to white; "
                                               "faint vertical lines every 0.5 s."));
            content.push_back(mcp::ImageContent(host::SpectrogramPng(res.l, res.r, kRate)));
        }
        if (!silent && spectrum && !notes.empty())
        {
            const auto& first = *std::min_element(notes.begin(), notes.end(), [](const host::Note& a, const host::Note& b) { return a.start < b.start; });
            const double from = first.start + std::min(0.1, first.length * 0.3);
            const double to = std::min(first.start + first.length, from + 1.0);
            content.push_back(mcp::TextContent("Spectrum of the first note held (" + host::NoteName(first.note) +
                                               "): log frequency to the right (20 Hz .. 20 kHz, lines at C1..C9), level up (0 dB = the strongest "
                                               "component, 10 dB grid down to -100 dB); orange ticks at the top mark the note's harmonics."));
            content.push_back(mcp::ImageContent(host::SpectrumPng(res.l, res.r, kRate, from, to, 440.0 * std::pow(2.0, (first.note - 69) / 12.0))));
        }
        r.result = {{"content", content}, {"isError", false}};
        r.finished = true;
    });
    return true;
}

// ---------------------------------------------------------------------------- tool list

const char* McpHub::Instructions()
{
    return "SampleCloud Chameleon is an instrument plugin inside a DAW that hosts a synth (CLAP or VST3). These tools let you design "
           "sounds on that synth: you cannot hear, so render gives you the sound as numbers and pictures.\n"
           "A good loop: get_status (which synth, which instance) -> snapshot save \"start\" -> list_parameters with a query "
           "(\"filter\", \"osc\", \"env\", \"lfo\") -> set_parameters -> render a note -> read the analysis and the spectrogram -> adjust. "
           "Change a few parameters at a time and render after each step, so you learn what each one does on this synth. "
           "Values are the synth's own: VST3 values are normalized 0..1, CLAP values are in each parameter's min..max; "
           "set_parameters also takes \"text\" (\"1200 Hz\", \"Saw\") where the synth parses it. Stepped parameters list their options. "
           "The user hears the same synth in the DAW: their project keeps your changes, and snapshot restore takes them back.";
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
                         "count, snapshots, which instance is the default. Call this first.",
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
                         "JSON analysis (level, stereo, envelope: attack/decay/sustain/release; spectrum of the first note: fundamental "
                         "and its pitch error in cents, harmonics 1..16 in dB, odd/even balance, centroid and rolloff (brightness), "
                         "flatness (0 tonal .. 1 noise), energy per band, strongest peaks; brightness over time), a spectrogram picture, a "
                         "spectrum picture of the first note, and the WAV file's path. Default: one C3 held 1.5 s. Render one long note to "
                         "judge a timbre, short notes for attack and release, a chord for width and beating.",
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
                             "phrase": {"type": "string", "enum": ["arp-chord", "chord", "bass", "hits"],
                                        "description": "instead of notes: sample.cloud's preview phrase (120 BPM)"},
                             "root": {"description": "the phrase's root note; default C3"},
                             "tail_max_s": {"type": "number", "minimum": 0, "maximum": 8,
                                            "description": "release tail kept after the last note-off, until silence; default 2"},
                             "images": {"type": "array", "items": {"type": "string", "enum": ["spectrogram", "spectrum"]},
                                        "description": "pictures to return; default both, [] for none"}
                         })J",
                         json::array(), true));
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
                         "Without index it uses the first free slot. Chameleon reloads the synth with the change and checks it kept it.",
                         R"J({
                             "collection": {"type": "string", "description": "e.g. \"modulations\""},
                             "index": {"type": "integer", "minimum": 0, "description": "the slot; leave out for the first free one"},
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
    tools.push_back(tool("dump_state", "Show the synth's state",
                         "The synth's own state decoded as JSON or XML text, or the part at path (a JSON Pointer such as "
                         "/settings/lfos, or an XML element such as mod). For finding where a synth keeps something, e.g. to "
                         "write a profile for it.",
                         R"J({
                             "path": {"type": "string"},
                             "max_chars": {"type": "integer", "minimum": 100, "maximum": 200000, "description": "default 20000"}
                         })J",
                         json::array(), true));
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
