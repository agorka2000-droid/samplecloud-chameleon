// Checks of src/upload_plan.cpp: the upload-config's "renders", which renders an upload makes, the
// body of POST /v1/me/presets/uploads and which bytes go to each file of its answer. No network.

#include "chameleon_state.h"
#include "cloud_session.h"
#include "host/preview_render.h"
#include "phrase_book.h"

#include <cmath>
#include <cstdio>
#include <fstream>

using nlohmann::json;
using namespace scc;

namespace
{
int g_failures = 0;
#define CHECK(cond)                                                                       \
    do                                                                                    \
    {                                                                                     \
        if (!(cond))                                                                      \
        {                                                                                 \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

const json kCategories = json::array({{{"name", "Bass"}, {"phrase", "bass"}, {"root", 48}},
                                      {{"name", "Leads"}, {"phrase", "arp-chord"}, {"root", 60}}});

void TestNotePhrase()
{
    CHECK(host::IsPreviewPhrase("note"));
    const auto notes = host::PhraseNotes("note", 48);
    CHECK(notes.size() == 1);
    CHECK(notes[0].note == 48 && notes[0].start == 0.0 && notes[0].length == 3.0 && notes[0].velocity == 100);
    CHECK(host::PhraseNotes("note", 60)[0].note == 60);
}

void TestOwnTags()
{
    CHECK(CloudSession::CleanTag("  #Mono ") == "monophonic");
    CHECK(CloudSession::CleanTag("Slow \t  Attack ") == "slow attack");
    CHECK(CloudSession::CleanTag(" # ").empty());
    CHECK(CloudSession::OppositeVoice("polyphonic") == "monophonic" && CloudSession::OppositeVoice("warm").empty());
    using Tags = std::vector<std::string>;
    CHECK(CloudSession::WithTagChanges({"polyphonic", "warm"}, {"monophonic"}, {}) == Tags({"warm", "monophonic"}));
    CHECK(CloudSession::WithTagChanges({"warm"}, {"warm", "dark"}, {"warm"}) == Tags({"warm", "dark"}));
    CHECK(CloudSession::WithTagChanges({"warm"}, {}, {"warm", "gone"}).empty());
    const std::map<std::string, int64_t> counts{{"pad", 9}, {"bass", 20}, {"polyphonic", 50}, {"night bus", 1}};
    CHECK(CloudSession::SuggestTags({"night drive", "warm"}, counts, {"pad"}, {"warm"}, "", 8) == Tags({"night drive", "polyphonic", "monophonic", "bass", "night bus"}));
    CHECK(CloudSession::SuggestTags({"night drive"}, counts, {}, {}, "night", 8) == Tags({"night drive", "night bus"}));
    CHECK(CloudSession::SuggestTags({}, counts, {"polyphonic"}, {}, "phonic", 8).empty());
    CHECK(CloudSession::SuggestTags({"a", "b", "c", "d", "e", "f"}, counts, {}, {}, "", 8) == Tags({"a", "b", "c", "d", "e", "polyphonic", "monophonic", "bass"}));
}

void TestSort()
{
    auto preset = [](const char* title, const char* synth, const char* category, const char* author) {
        samplecloud::Asset a;
        a.title = title;
        a.raw = {{"preset", {{"plugin", {{"slug", synth}, {"name", synth}}}, {"category", category}, {"author", author}}}};
        return a;
    };
    const std::vector<samplecloud::Asset> all = {preset("b", "Vital", "Pads", "Zoe"), preset("a", "Vital", "Arps", ""), preset("D", "Odin 2", "Pads", "amy"),
                                                 preset("c", "Vital", "", "Amy"), preset("e", "Odin 2", "Arps", "Zoe")};
    auto order = [&](PresetSort by, bool descending) {
        auto items = all;
        SortPresets(items, by, descending);
        std::string s;
        for (const auto& a : items) s += a.title;
        return s;
    };
    CHECK(order(PresetSort::Default, false) == "abcDe" && order(PresetSort::Title, true) == "eDcba");
    CHECK(order(PresetSort::Synth, false) == "Deabc" && order(PresetSort::Synth, true) == "abcDe");
    // one synth after another within a category or an author; without a value: last both ways
    CHECK(order(PresetSort::Category, false) == "eaDbc" && order(PresetSort::Category, true) == "Dbeac");
    CHECK(order(PresetSort::Author, false) == "Dceba" && order(PresetSort::Author, true) == "ebDca");
}

void TestUpdate()
{
    const auto mine = ParseMyPresets({{"data", json::array({{{"id", "ast_1"}, {"title", "Night Ferry"}, {"description", nullptr}, {"status", "published"},
                                                             {"plugin", {{"slug", "vital"}, {"name", "Vital"}}}, {"category", "Pads"}, {"license", "cc0-1.0"},
                                                             {"tags", {"warm", "dark"}}, {"preset_format", "clap-preset"}, {"revision", 3}, {"preview_sequence", "seq_1"}},
                                                            {{"id", "ast_2"}, {"status", "private"}, {"preset_format", "vstpreset"}}, // an older server: no revision
                                                            {{"title", "no id"}}, "x"})}});
    CHECK(mine.size() == 2);
    const MyPreset& p = mine.at("ast_1");
    CHECK(p.title == "Night Ferry" && p.description.empty() && p.category == "Pads" && p.productSlug == "vital" && p.revision == 3 && p.IsPublic());
    CHECK(p.tags.size() == 2 && p.tags[1] == "dark");
    CHECK(p.previewSequence == "seq_1" && mine.at("ast_2").previewSequence.empty());
    CHECK(ParseMyPresets(json::object()).empty());

    UploadConfig c = ParseUploadConfig({{"updates", true}});
    CHECK(c.updates && !ParseUploadConfig(json::object()).updates);
    CHECK(CanUpdatePreset(c, p, "clap") && !CanUpdatePreset(c, p, "vst3"));
    CHECK(!CanUpdatePreset(c, mine.at("ast_2"), "vst3"));
    MyPreset down = p;
    down.status = "rejected";
    CHECK(!CanUpdatePreset(c, down, "clap"));
    CHECK(!CanUpdatePreset(ParseUploadConfig(json::object()), p, "clap")); // the server would make a second preset

    PresetUpload u;
    u.title = "Night Ferry";
    u.license = "cc0-1.0";
    u.makePublic = true;
    const json fresh = UploadRequestBody(u);
    CHECK(!fresh.contains("asset_id") && !fresh.contains("base_revision"));
    CHECK(fresh["metadata"]["license"] == "cc0-1.0" && fresh["metadata"]["public"] == true);
    u.assetId = "ast_1";
    u.baseRevision = 3;
    const json update = UploadRequestBody(u);
    CHECK(update["asset_id"] == "ast_1" && update["base_revision"] == 3);
    CHECK(update["metadata"]["title"] == "Night Ferry" && !update["metadata"].contains("license") && !update["metadata"].contains("public"));

    ChameleonState s;
    s.hasPlugin = true;
    s.plugin.id = "x";
    s.preset = {"ast_1", "Night Ferry", "vital", "p.clap-preset", 3};
    s.upload.openedFor = "k";
    s.upload.updateId = "ast_1";
    ChameleonState back;
    CHECK(ParseChameleonState(SerializeChameleonState(s), back));
    CHECK(back.preset.revision == 3 && back.upload == s.upload);
}

void TestConfig()
{
    // an older server: no renders, only the preview
    const UploadConfig old = ParseUploadConfig({{"categories", kCategories}, {"limits", {{"preview_bytes", 8000000}}}});
    CHECK(!old.rendersGiven && old.renders.empty());
    CHECK(old.previewBytes == 8000000);
    CHECK(old.categories.size() == 2 && old.categories[1].root == 60);
    const auto onlyPreview = RendersToMake(old, "bass", 48);
    CHECK(onlyPreview.size() == 1 && onlyPreview[0].name == "preview" && onlyPreview[0].phrase == "bass" && onlyPreview[0].root == 48);

    // the protocol's example, plus what Chameleon must leave out
    const UploadConfig c = ParseUploadConfig({{"categories", kCategories},
                                              {"renders", json::array({{{"name", "preview"}, {"phrase", "category"}},
                                                                       {{"name", "note"}, {"phrase", "note"}, {"root", 48}},
                                                                       {{"name", "glide"}, {"phrase", "portamento"}},
                                                                       {{"name", "note"}, {"phrase", "chord"}},
                                                                       {{"name", "preset"}, {"phrase", "note"}},
                                                                       {{"name", "again"}, {"phrase", "category"}},
                                                                       {{"phrase", "note"}}})}});
    CHECK(c.rendersGiven && c.renders.size() == 6); // the one without a name is dropped
    const auto r = RendersToMake(c, "arp-chord", 60);
    CHECK(r.size() == 3);
    CHECK(r[0].name == "preview" && r[0].phrase == "arp-chord" && r[0].root == 60);
    CHECK(r[1].name == "note" && r[1].phrase == "note" && r[1].root == 48);
    CHECK(r[2].name == "again" && r[2].phrase == "arp-chord" && r[2].root == 60);

    // renders at another tempo have a list of their own; one with no usable tempo is dropped
    const UploadConfig t = ParseUploadConfig({{"renders", json::array({{{"name", "preview"}, {"phrase", "category"}}, {{"name", "note"}, {"phrase", "note"}, {"root", 48}}})},
                                              {"tempo_renders", json::array({{{"name", "note-tempo"}, {"phrase", "note"}, {"root", 48}, {"tempo", 87}},
                                                                             {{"name", "no-tempo"}, {"phrase", "note"}}, {{"name", "fast"}, {"phrase", "note"}, {"tempo", 4000}}, "x"})}});
    const auto tempos = RendersToMake(t, "bass", 36);
    CHECK(tempos.size() == 3);
    CHECK(tempos[0].tempo == 120.0 && tempos[1].tempo == 120.0);
    CHECK(tempos[2].name == "note-tempo" && tempos[2].tempo == 87.0 && tempos[2].root == 48 && tempos[2].notes.size() == 1);

    // an empty list: still the preview
    const UploadConfig none = ParseUploadConfig({{"renders", json::array()}});
    CHECK(none.rendersGiven && RendersToMake(none, "chord", 36).size() == 1);
    // a category without a known phrase plays arp-chord, as the preview did before
    CHECK(RendersToMake(none, "", 48)[0].phrase == "arp-chord");
}

// What the preview plays: a sequence of the user's or a built-in one instead of the category's phrase.
void TestSequences()
{
    auto note = [](double start, double length) { return json{{"note", 40}, {"start", start}, {"length", length}, {"velocity", 30}}; };
    json config = {{"categories", kCategories},
                   {"renders", json::array({{{"name", "preview"}, {"phrase", "category"}}, {{"name", "again"}, {"phrase", "category"}}})},
                   {"limits", {{"preview_seconds", 15}}},
                   {"sequences_url", "https://sample.cloud/sequences"},
                   {"sequences", json::array({{{"id", "seq_1"}, {"name", "Mine"}, {"category", nullptr}, {"bpm", 96}, {"seconds", 1}, {"notes", {note(0, 0.5), note(9.5, 0.5)}}},
                                              {{"id", "seq_2"}, {"name", "Funk"}, {"category", "Bass"}, {"bpm", 100}, {"notes", {note(0, 13.5)}}},
                                              {{"id", "seq_3"}, {"name", "Long"}, {"category", "Bass"}, {"bpm", 100}, {"notes", {note(0, 14.5)}}},
                                              {{"id", "seq_4"}, {"name", "Empty"}, {"bpm", 100}, {"notes", json::array()}},
                                              {{"id", "seq_5"}, {"name", "Backwards"}, {"bpm", 100}, {"notes", {note(0, 1), note(1, -1)}}},
                                              {{"name", "No id"}, {"bpm", 100}, {"notes", {note(0, 1)}}}, "x"})}};
    const UploadConfig c = ParseUploadConfig(config);
    CHECK(c.sequencesUrl == "https://sample.cloud/sequences");
    CHECK(c.sequences->size() == 3); // the ones that cannot be played are left out
    const UploadSequence* mine = c.Sequence("seq_1");
    CHECK(mine && mine->name == "Mine" && mine->category.empty() && mine->tempo == 96.0 && mine->seconds == 10.0 && mine->notes[0].velocity == 30);
    CHECK(c.Sequence("seq_2") && c.Sequence("seq_2")->category == "Bass");
    CHECK(!c.Sequence("seq_3") && !c.Sequence("") && !c.Sequence("gone")); // too long, none, deleted

    // only the preview plays it; its tail stays within the longest preview
    const auto r = RendersToMake(c, "bass", 48, mine);
    CHECK(r.size() == 2);
    CHECK(r[0].name == "preview" && r[0].sequence == "seq_1" && r[0].notes.size() == 2 && r[0].notes[0].note == 40 && r[0].tempo == 96.0 && r[0].tailMax == 2.0);
    CHECK(r[1].sequence.empty() && r[1].phrase == "bass" && r[1].tempo == 120.0 && r[1].notes.size() == host::PhraseNotes("bass", 48).size());
    CHECK(RendersToMake(c, "bass", 48, c.Sequence("seq_2"))[0].tailMax == 1.5);
    CHECK(RendersToMake(c, "bass", 48)[0].sequence.empty());

    PresetUpload u;
    u.phrase = "bass";
    CHECK(!UploadRequestBody(u)["metadata"].contains("sequence"));
    u.sequence = "seq_1";
    const json meta = UploadRequestBody(u)["metadata"];
    CHECK(meta["sequence"] == "seq_1" && !meta.contains("phrase") && !meta.contains("root"));

    // an older server has none
    const UploadConfig old = ParseUploadConfig({{"categories", kCategories}});
    CHECK(old.sequences && old.sequences->empty() && old.sequencesUrl.empty() && old.previewSeconds == 15.0);
}

void TestBodyAndFiles()
{
    PresetUpload u;
    u.preset = {1, 2, 3};
    u.filename = "Glassy Pluck.clap-preset";
    u.previewWav = {4, 5, 6, 7};
    u.pluginFormat = "clap";
    u.title = "Glassy Pluck";
    u.category = "Leads";
    u.phrase = "arp-chord";
    u.root = 60;
    u.renders.push_back({"note", "note", 48, {8, 9}});
    u.renders.push_back({"empty", "note", 48, {}});

    const json body = UploadRequestBody(u);
    CHECK(body["preset"]["size_bytes"] == 3 && body["preset"]["filename"] == "Glassy Pluck.clap-preset");
    CHECK(body["preset"]["sha256"] == "039058c6f2c0cb492c533b0a4d14ef77cc0f78abccced5287d84a1a2011cfb81");
    CHECK(body["preview"]["size_bytes"] == 4);
    CHECK(body["metadata"]["phrase"] == "arp-chord" && body["metadata"]["root"] == 60);
    CHECK(body["renders"].size() == 1);
    CHECK(body["renders"][0]["name"] == "note" && body["renders"][0]["size_bytes"] == 2 && body["renders"][0]["sha256"].get<std::string>().size() == 64);
    CHECK(body["rights"] == true);

    CHECK(UploadFileBytes(u, "preset") == &u.preset);
    CHECK(UploadFileBytes(u, "preview") == &u.previewWav);
    CHECK(UploadFileBytes(u, "note") == &u.renders[0].wav);
    CHECK(UploadFileBytes(u, "empty") == nullptr);
    CHECK(UploadFileBytes(u, "glide") == nullptr);

    // no extra renders: the body is as before (no "renders" key)
    PresetUpload plain = u;
    plain.renders.clear();
    plain.previewWav.clear();
    const json b2 = UploadRequestBody(plain);
    CHECK(!b2.contains("renders") && !b2.contains("preview"));
    CHECK(UploadFileBytes(plain, "preview") == nullptr);
}
} // namespace

bool SameNotes(const std::vector<host::Note>& a, const std::vector<host::Note>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::abs(a[i].start - b[i].start) > 1e-9 || std::abs(a[i].length - b[i].length) > 1e-9 || a[i].note != b[i].note ||
            a[i].velocity != b[i].velocity)
            return false;
    return true;
}

void TestPhraseBook()
{
    // the server's phrases are Chameleon's own, note for note (the copy an older server leaves it with)
    std::ifstream in(SCC_PHRASES_FIXTURE);
    CHECK(in.good());
    const json fixture = json::parse(in, nullptr, false);
    const PhraseBook server = ParsePhraseBook(fixture);
    CHECK(server.phrases.size() == 5);
    CHECK(server.tailMax == 2.0);
    for (const char* name : {"arp-chord", "chord", "bass", "hits", "note"})
        for (int root : {36, 48, 60})
        {
            CHECK(server.phrases.count(name) == 1);
            CHECK(SameNotes(NotesOf(server, name, root), host::PhraseNotes(name, root)));
        }

    // a phrase only the server knows, a changed one, and ones that break the limits
    const json j = {{"tail_max_s", 3.5},
                    {"phrases",
                     {{"pluck", json::array({{{"n", 0}, {"start", 0}, {"length", 0.1}}, {{"n", 12}, {"start", 0.5}, {"length", 0.1}, {"velocity", 90}}})},
                      {"note", json::array({{{"n", 0}, {"start", 0}, {"length", 2}, {"velocity", 80}}})},
                      {"too-long", json::array({{{"n", 0}, {"start", 19}, {"length", 2}}})},
                      {"bad-velocity", json::array({{{"n", 0}, {"start", 0}, {"length", 1}, {"velocity", 0}}})},
                      {"not-notes", "chord"},
                      {"empty", json::array()},
                      {"category", json::array({{{"n", 0}, {"start", 0}, {"length", 1}}})}}}};
    const PhraseBook b = ParsePhraseBook(j);
    CHECK(b.tailMax == 3.5);
    CHECK(b.phrases.size() == 2);
    CHECK(KnowsPhrase(b, "pluck"));
    CHECK(KnowsPhrase(b, "bass")); // Chameleon's own still plays
    CHECK(!KnowsPhrase(b, "too-long"));
    CHECK(!KnowsPhrase(b, "category"));
    const auto pluck = NotesOf(b, "pluck", 60);
    CHECK(pluck.size() == 2 && pluck[1].note == 72 && pluck[1].start == 0.5 && pluck[1].velocity == 90 && pluck[0].velocity == 100);
    const auto note = NotesOf(b, "note", 48);
    CHECK(note.size() == 1 && note[0].length == 2.0 && note[0].velocity == 80); // the server's wins
    CHECK(NotesOf(b, "chord", 127)[1].note == 127);                            // clamped to MIDI
    CHECK(NotesOf(b, "nope", 48).empty());
    const auto names = PhraseNames(b);
    CHECK(names.size() == 6 && names[0] == "note" && names[1] == "pluck" && names.back() == "hits");
    CHECK(ParsePhraseBook(json::object()).phrases.empty() && ParsePhraseBook(json::object()).tailMax == 2.0);
    CHECK(ParsePhraseBook(json{{"tail_max_s", 99}}).tailMax == 10.0);

    // upload-config: the renders play the server's notes; a phrase only it knows is rendered too
    json config = {{"categories", json::array({{{"name", "Plucks"}, {"phrase", "pluck"}, {"root", 60}}})},
                   {"renders", json::array({{{"name", "preview"}, {"phrase", "category"}}, {{"name", "note"}, {"phrase", "note"}, {"root", 48}},
                                            {{"name", "stab"}, {"phrase", "pluck"}, {"root", 36}}, {{"name", "odd"}, {"phrase", "unknown"}}})},
                   {"phrases", j["phrases"]},
                   {"tail_max_s", 3.5}};
    const UploadConfig c = ParseUploadConfig(config);
    const auto renders = RendersToMake(c, "pluck", 60);
    CHECK(renders.size() == 3);
    CHECK(renders[0].name == "preview" && renders[0].phrase == "pluck" && renders[0].notes.size() == 2 && renders[0].notes[0].note == 60);
    CHECK(renders[0].tailMax == 3.5);
    CHECK(renders[1].name == "note" && renders[1].notes.size() == 1 && renders[1].notes[0].length == 2.0);
    CHECK(renders[2].name == "stab" && renders[2].notes[1].note == 48);
    // an older server sends no phrases: Chameleon's own, and a phrase it does not know falls back to arp-chord
    config.erase("phrases");
    config.erase("tail_max_s");
    const auto old = RendersToMake(ParseUploadConfig(config), "pluck", 60);
    CHECK(old.size() == 2 && old[0].phrase == "arp-chord" && SameNotes(old[0].notes, host::PhraseNotes("arp-chord", 60)));
    CHECK(old[1].name == "note" && SameNotes(old[1].notes, host::PhraseNotes("note", 48)) && old[1].tailMax == 2.0);

    // the book is shared by the process
    CHECK(PhrasesAge() < 0);
    RememberPhrases(b);
    CHECK(PhrasesAge() >= 0 && CurrentPhrases().phrases.count("pluck") == 1);
}

void TestFormHelpers()
{
    // the synth's word or the preset's folder against sample.cloud's categories
    const UploadConfig c = ParseUploadConfig({{"categories", json::array({{{"name", "Bass"}}, {{"name", "Leads"}}, {{"name", "Pads"}}, {{"name", "Arps & Sequences"}}})}});
    CHECK(CategoryFromHints(c, {"Lead"}) == 1);
    CHECK(CategoryFromHints(c, {"basses "}) == 0);
    CHECK(CategoryFromHints(c, {"PADS"}) == 2);
    CHECK(CategoryFromHints(c, {"arps & sequences"}) == 3);
    CHECK(CategoryFromHints(c, {"Drag & Drop", "Leads"}) == 1); // the first hint that names one
    CHECK(CategoryFromHints(c, {"Drag & Drop", ""}) == -1);
    CHECK(CategoryFromHints(c, {}) == -1);

    // trimmed, lower case, no repeats, nothing over 40 characters, at most the limit
    const auto t = CleanTags({" Warm ", "warm", "", "  ", "Lo-Fi", std::string(41, 'a'), "evolving", "dark"}, 3);
    CHECK(t.size() == 3 && t[0] == "warm" && t[1] == "lo-fi" && t[2] == "evolving");
    CHECK(CleanTags({"a", "b"}, 0).empty());
}

// The upload form's draft goes with the project: saved, read back, and absent when there is none.
void TestDraftState()
{
    ChameleonState s;
    s.hasPlugin = true;
    s.plugin.id = "com.example.synth";
    s.plugin.name = "Synth";
    s.blob = {1, 2, 3};
    s.upload.openedFor = "com.example.synth\nNight Ferry\n";
    s.upload.title = "Night Ferry";
    s.upload.description = "A slow pad \"with\" quotes";
    s.upload.tags = "warm, evolving";
    s.upload.category = "Pads";
    s.upload.sequence = "seq_1";
    s.upload.license = "cc-by-4.0";
    s.upload.author = "Someone";
    s.upload.makePublic = true;
    ChameleonState back;
    CHECK(ParseChameleonState(SerializeChameleonState(s), back));
    CHECK(back.upload == s.upload);
    CHECK(back.blob == s.blob);

    s.upload = {};
    CHECK(ParseChameleonState(SerializeChameleonState(s), back) && back.upload.Empty());

    // the Presets page's filters too, the ones left out included
    CHECK(back.browser == BrowserFilters{});
    s.browser.query = "night";
    s.browser.category = "Arps & Sequences";
    s.browser.product = "odin-2";
    s.browser.tags = {"warm"};
    s.browser.notTags = {"mono", "lo-fi"};
    s.browser.hearted = true;
    s.browser.sort = "synth";
    s.browser.descending = true;
    CHECK(ParseChameleonState(SerializeChameleonState(s), back) && back.browser == s.browser);
}

int main()
{
    TestNotePhrase();
    TestConfig();
    TestSequences();
    TestUpdate();
    TestSort();
    TestOwnTags();
    TestBodyAndFiles();
    TestPhraseBook();
    TestFormHelpers();
    TestDraftState();
    if (g_failures) std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    else std::printf("upload: all checks passed\n");
    return g_failures ? 1 : 0;
}
