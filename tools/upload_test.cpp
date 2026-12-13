// Checks of src/upload_plan.cpp: the upload-config's "renders", which renders an upload makes, the
// body of POST /v1/me/presets/uploads and which bytes go to each file of its answer. No network.

#include "cloud_session.h"
#include "host/preview_render.h"

#include <cstdio>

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

    // an empty list: still the preview
    const UploadConfig none = ParseUploadConfig({{"renders", json::array()}});
    CHECK(none.rendersGiven && RendersToMake(none, "chord", 36).size() == 1);
    // a category without a known phrase plays arp-chord, as the preview did before
    CHECK(RendersToMake(none, "", 48)[0].phrase == "arp-chord");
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

int main()
{
    TestNotePhrase();
    TestConfig();
    TestBodyAndFiles();
    if (g_failures) std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    else std::printf("upload: all checks passed\n");
    return g_failures ? 1 : 0;
}
