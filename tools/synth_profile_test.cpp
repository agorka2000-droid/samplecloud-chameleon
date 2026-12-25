// synth_profile_test: the built-in profiles parse, and describe / edit work on state shaped like
// Vital's (JSON), Odin 2's (a JUCE XML block), Surge XT's ("sub3", XML, wavetables) and u-he's (.h2p
// text). Exit code 0 when all pass.

#include "synth_profile.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{

int g_failed = 0;

void Expect(const char* what, bool ok, const std::string& detail = {})
{
    if (ok) return;
    std::printf("FAIL %s %s\n", what, detail.c_str());
    ++g_failed;
}

std::vector<uint8_t> Bytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

} // namespace

int Run();

/// Each file a synth's own state: it decodes, and encodes back to the same bytes.
int RoundTrip(int argc, char** argv)
{
    int failed = 0;
    for (int i = 1; i < argc; ++i)
    {
        std::ifstream in(argv[i], std::ios::binary);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::string error;
        auto doc = scc::DecodePatch("", bytes, error);
        const bool same = doc && doc->Encode() == bytes;
        std::printf("%s %s: %s, %zu bytes\n", same ? "same" : "FAIL", argv[i], doc ? doc->Container().c_str() : error.c_str(), bytes.size());
        failed += same ? 0 : 1;
    }
    return failed ? 1 : 0;
}

int main(int argc, char** argv)
{
    try
    {
        if (argc > 1) return RoundTrip(argc, argv); // synth-profile-test state files...: decode and encode real states
        return Run();
    }
    catch (const std::exception& e)
    {
        std::printf("FAIL exception: %s\n", e.what());
        return 1;
    }
}

int Run()
{
    using namespace scc;
    using nlohmann::json;
    std::vector<std::string> problems;
    const auto profiles = LoadProfiles("", &problems);
    Expect("built-in profiles", profiles.size() == 8 && problems.empty());

    host::PluginDesc vital;
    vital.format = host::Format::Vst3;
    vital.id = "56535456697461766974616c00000000";
    const SynthProfile* vp = MatchProfile(profiles, vital);
    Expect("vital matched", vp && vp->id == "vital");
    if (!vp) return 1;

    // Vital: 64 slots, two of them used here; a NUL after the JSON as Vital writes it
    json st = {{"author", "a"}, {"comments", ""}, {"preset_name", "P"}, {"synth_version", "1.6.4"}};
    json mods = json::array();
    for (int i = 0; i < 64; ++i) mods.push_back({{"destination", ""}, {"source", ""}});
    mods[0] = {{"destination", "filter_1_cutoff"}, {"source", "lfo_1"}};
    json settings = {{"modulations", mods}, {"filter_1_cutoff", 60.0}, {"osc_1_level", 0.7}};
    for (int i = 1; i <= 64; ++i)
    {
        settings["modulation_" + std::to_string(i) + "_amount"] = i == 1 ? 0.5 : 0.0;
        settings["modulation_" + std::to_string(i) + "_bipolar"] = 0.0;
    }
    st["settings"] = settings;
    std::string text = st.dump();
    text.push_back('\0');
    std::string error;
    auto doc = DecodePatch("json", Bytes(text), error);
    Expect("vital decodes", doc != nullptr, error);
    if (!doc) return 1;
    json d = DescribePatch(*vp, *doc);
    Expect("vital name", d["fields"]["name"] == "P", d["fields"].dump());
    Expect("vital one used", d["collections"]["modulations"]["items"].size() == 1 && d["collections"]["modulations"]["free"] == 63,
           d["collections"]["modulations"].dump());
    Expect("vital item", d["collections"]["modulations"]["items"][0]["source"] == "lfo_1" &&
                             d["collections"]["modulations"]["items"][0]["amount"] == 0.5);

    ItemEdit e;
    e.collection = "modulations";
    e.set = {{"source", "ENV_2"}, {"destination", "osc_1_level"}, {"amount", -0.25}};
    int index = -1;
    Expect("vital add", EditCollection(*vp, *doc, e, index, error) && index == 1, error);
    auto again = DecodePatch("json", doc->Encode(), error);
    Expect("vital re-decodes", again && ItemMatches(*vp, *again, e, 1));
    Expect("vital keeps the NUL", doc->Encode().back() == 0);
    json item = ReadItem(*vp, *again, "modulations", 1);
    Expect("vital added", item["source"] == "env_2" && item["destination"] == "osc_1_level" && item["amount"] == -0.25, item.dump());

    ItemEdit bad = e;
    bad.set = {{"source", "lfo_99"}};
    Expect("vital bad source", !EditCollection(*vp, *doc, bad, index, error));
    bad.set = {{"destination", "no_such_param"}};
    Expect("vital bad destination", !EditCollection(*vp, *doc, bad, index, error));
    bad.set = {{"amount", 3}};
    Expect("vital amount range", !EditCollection(*vp, *doc, bad, index, error));

    ItemEdit clear;
    clear.collection = "modulations";
    clear.index = 0;
    clear.clear = true;
    Expect("vital clear", EditCollection(*vp, *doc, clear, index, error), error);
    d = DescribePatch(*vp, *doc);
    Expect("vital cleared", d["collections"]["modulations"]["free"] == 63, d["collections"]["modulations"].dump());

    // Vital wavetables: made from frames, put into a slot, read back
    {
        json wt0 = {{"name", "Init"}, {"groups", json::array({{{"components", json::array({{{"type", "Wave Source"}, {"keyframes", json::array({{{"position", 0}}})}}})}}})}};
        json& settingsRef = st["settings"];
        settingsRef["wavetables"] = json::array({wt0, wt0, wt0});
        std::string wtText = st.dump();
        wtText.push_back('\0');
        auto wdoc = DecodePatch("json", Bytes(wtText), error);
        Expect("vital wavetable doc", wdoc != nullptr, error);
        json assets = DescribeAssets(*vp, *wdoc);
        Expect("vital wavetable slots", assets["wavetables"]["slots"]["osc_2"]["name"] == "Init" && assets["wavetables"]["slots"]["osc_2"]["keyframes"] == 1,
               assets.dump());
        json spec = {{"name", "Sine to Saw"},
                     {"frames", json::array({{{"shape", "sine"}}, {{"harmonics", json::array({1, 0.5, 0.33, 0.25})}}, {{"shape", "saw"}}})}};
        json made;
        Expect("vital generate", GenerateAsset(*vp, "wavetables", spec, made, error), error);
        const json& kfs = made["groups"][0]["components"][0]["keyframes"];
        Expect("vital keyframes", kfs.size() == 3 && kfs[1]["position"] == 128 && kfs[2]["position"] == 256 &&
                                      kfs[0]["wave_data"].get<std::string>().size() == 10924,
               kfs.dump().substr(0, 200));
        Expect("vital morph", made["groups"][0]["components"][0]["interpolation"] == 1 && made["name"] == "Sine to Saw");
        std::string slotName;
        Expect("vital set slot", SetAsset(*vp, *wdoc, "wavetables", "OSC 2", made, slotName, error) && slotName == "osc_2", error);
        Expect("vital set by number", SetAsset(*vp, *wdoc, "wavetables", "3", made, slotName, error) && slotName == "osc_3", error);
        Expect("vital bad slot", !SetAsset(*vp, *wdoc, "wavetables", "osc_4", made, slotName, error));
        auto back = DecodePatch("json", wdoc->Encode(), error);
        assets = DescribeAssets(*vp, *back);
        Expect("vital wavetable set", assets["wavetables"]["slots"]["osc_2"]["name"] == "Sine to Saw" && assets["wavetables"]["slots"]["osc_2"]["keyframes"] == 3 &&
                                          assets["wavetables"]["slots"]["osc_1"]["name"] == "Init",
               assets.dump());
        // the waveform reader gives back what the generator was given
        json two;
        Expect("vital generate two", GenerateAsset(*vp, "wavetables",
                                                   {{"frames", json::array({{{"shape", "sine"}}, {{"harmonics", json::array({1, 0.5})}, {"phases_deg", json::array({0, 90})}}})}},
                                                   two, error), error);
        AssetReadOptions ro;
        ro.harmonics = 4;
        ro.points = 8;
        json read = ReadAsset(*vp, "wavetables", two, ro, error);
        const json& rf = read["components"][0]["frames"];
        Expect("read frames", rf.size() == 2 && rf[1]["position"] == 256, read.dump().substr(0, 300));
        if (rf.size() == 2)
        {
            Expect("read sine", std::fabs(rf[0]["harmonics"][0].get<double>() - 1) < 0.01 && rf[0]["harmonics"][1].get<double>() < 0.01, rf[0].dump());
            const double h1 = rf[1]["harmonics"][0].get<double>(), h2 = rf[1]["harmonics"][1].get<double>();
            Expect("read ratio", std::fabs(h2 / h1 - 0.5) < 0.01 && std::fabs(rf[1]["phases_deg"][1].get<double>() - 90) < 1.5 &&
                                     std::fabs(rf[1]["phases_deg"][0].get<double>()) < 1.5,
                   rf[1].dump());
            Expect("read shape", rf[0]["shape"].size() == 8 && std::fabs(rf[0]["shape"][2].get<double>() - 1) < 0.01, rf[0]["shape"].dump());
        }
        std::string gotSlot;
        json got;
        Expect("get asset", GetAsset(*vp, *back, "wavetables", "osc 2", got, gotSlot, error) && got["name"] == "Sine to Saw" && gotSlot == "osc_2", error);
        Expect("dump shortens", back->Dump("/settings/wavetables/1", 100000, 200).find("characters:") != std::string::npos &&
                                    back->Dump("/settings/wavetables/1", 100000, 0).find("characters:") == std::string::npos);

        json badSpec = {{"frames", json::array({{{"shape", "blob"}}})}};
        Expect("vital bad shape", !GenerateAsset(*vp, "wavetables", badSpec, made, error));
        badSpec = {{"frames", json::array({{{"shape", "sine"}, {"position", 10}}, {{"shape", "saw"}, {"position", 5}}})}};
        Expect("vital positions go up", !GenerateAsset(*vp, "wavetables", badSpec, made, error));
    }

    // Odin 2: a JUCE state block with <misc patch_name> and <mod> rows of codes
    host::PluginDesc odin;
    odin.format = host::Format::Clap;
    odin.id = "com.thewavewarden.odin2";
    const SynthProfile* op = MatchProfile(profiles, odin);
    Expect("odin matched", op && op->id == "odin2");
    if (!op) return 1;
    std::string rows;
    for (int i = 0; i < 9; ++i)
        for (const char* a : {"source_row_", "dest_1_row_", "dest_2_row_", "scale_row_"}) rows += std::string(" ") + a + std::to_string(i) + "=\"0\"";
    for (int i = 0; i < 9; ++i)
        for (const char* a : {"amount_0_row_", "amount_1_row_", "amount_2_row_"}) rows += std::string(" ") + a + std::to_string(i) + "=\"0.0\"";
    const std::string xml = "<?xml version=\"1.0\"?> <Odin><misc patch_name=\"Init Patch\" version_minor=\"3\"/><mod" + rows + "/></Odin>";
    std::vector<uint8_t> block = {'V', 'C', '2', '!', 0, 0, 0, 0};
    const uint32_t len = uint32_t(xml.size() + 1);
    for (int i = 0; i < 4; ++i) block[4 + size_t(i)] = uint8_t(len >> (8 * i));
    block.insert(block.end(), xml.begin(), xml.end());
    block.push_back(0);
    auto odoc = DecodePatch("juce-xml", block, error);
    Expect("odin decodes", odoc != nullptr, error);
    if (!odoc) return 1;
    d = DescribePatch(*op, *odoc);
    Expect("odin name", d["fields"]["name"] == "Init Patch");
    Expect("odin all free", d["collections"]["modulations"]["free"] == 9, d["collections"]["modulations"].dump());
    ItemEdit oe;
    oe.collection = "modulations";
    oe.set = {{"source", "LFO 1"}, {"destination_1", "Osc1 Pitch Exp"}, {"amount_1", 0.5}};
    Expect("odin add", EditCollection(*op, *odoc, oe, index, error) && index == 0, error);
    const auto enc = odoc->Encode();
    const std::string encText(enc.begin() + 8, enc.end() - 1);
    Expect("odin codes", encText.find("source_row_0=\"300\"") != std::string::npos && encText.find("dest_1_row_0=\"2\"") != std::string::npos &&
                             encText.find("amount_0_row_0=\"0.5\"") != std::string::npos,
           encText.substr(encText.find("<mod"), 200));
    const uint32_t newLen = uint32_t(enc[4]) | uint32_t(enc[5]) << 8 | uint32_t(enc[6]) << 16 | uint32_t(enc[7]) << 24;
    Expect("odin block length", newLen == enc.size() - 8);
    auto oagain = DecodePatch("juce-xml", enc, error);
    Expect("odin item", oagain && ReadItem(*op, *oagain, "modulations", 0)["source"] == "LFO 1" && ItemMatches(*op, *oagain, oe, 0));
    Expect("odin auto decode", DecodePatch("", block, error) != nullptr);

    // Vaporizer2: a JUCE state block whose root holds the patch's name and category, and whose
    // parameters (the modulation matrix among them) keep the text they show
    host::PluginDesc vap;
    vap.format = host::Format::Vst3;
    vap.id = "abcdef019182faeb5661737456617032";
    const SynthProfile* vpp = MatchProfile(profiles, vap);
    Expect("vaporizer2 matched", vpp && vpp->id == "vaporizer2");
    if (!vpp) return 1;
    std::string vparams;
    for (int n = 1; n <= 16; ++n)
    {
        const std::string k = std::to_string(n);
        vparams += "<PARAM id=\"m_uModMatSrce" + k + "\" text=\"---\"/><PARAM id=\"m_uModMatDest" + k + "\" text=\"---\"/><PARAM id=\"m_fModMatVal" + k +
                   "\" text=\"0\"/><PARAM id=\"m_fModMatCurve" + k + "\" text=\"0\"/><PARAM id=\"m_uModMatPolarity" + k + "\" text=\"Bipolar\"/>";
    }
    const std::string vxml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?> <VASTvaporizer2 PatchVersion=\"VASTVaporizerParamsV2.20000\" "
                             "PatchName=\"Init Patch\" PatchCategory=\"SY\" PatchAuthor=\"VASTDynamics\">" +
                             vparams + "<chunkData><oscBank0 waveTableName=\"Basic Saw\" numPositions=\"1\"/></chunkData></VASTvaporizer2>";
    std::vector<uint8_t> vblock = {'V', 'C', '2', '!', 0, 0, 0, 0};
    const uint32_t vlen = uint32_t(vxml.size() + 1);
    for (int i = 0; i < 4; ++i) vblock[4 + size_t(i)] = uint8_t(vlen >> (8 * i));
    vblock.insert(vblock.end(), vxml.begin(), vxml.end());
    vblock.push_back(0);
    auto vdoc = DecodePatch("juce-xml", vblock, error);
    Expect("vaporizer2 decodes", vdoc != nullptr, error);
    if (!vdoc) return 1;
    d = DescribePatch(*vpp, *vdoc);
    Expect("vaporizer2 fields", d["fields"]["name"] == "Init Patch" && d["fields"]["category"] == "SY" && d["fields"]["osc_a_wavetable"] == "Basic Saw",
           d["fields"].dump());
    Expect("vaporizer2 all free", d["collections"]["modulations"]["free"] == 16, d["collections"]["modulations"].dump());
    ItemEdit ve;
    ve.collection = "modulations";
    ve.set = {{"source", "LFO1"}, {"destination", "Filter1Cutoff"}, {"amount", 40}, {"polarity", "Unipolar"}};
    Expect("vaporizer2 add", EditCollection(*vpp, *vdoc, ve, index, error) && index == 0, error);
    ItemEdit vbad;
    vbad.collection = "modulations";
    vbad.set = {{"source", "LFO9"}};
    Expect("vaporizer2 unknown source", !EditCollection(*vpp, *vdoc, vbad, index, error));
    const auto venc = vdoc->Encode();
    const std::string vText(venc.begin() + 8, venc.end() - 1);
    Expect("vaporizer2 texts",
           vText.find("id=\"m_uModMatSrce1\" text=\"LFO1\"") != std::string::npos && vText.find("id=\"m_uModMatDest1\" text=\"Filter1Cutoff\"") != std::string::npos &&
               vText.find("id=\"m_fModMatVal1\" text=\"40\"") != std::string::npos && vText.find("id=\"m_uModMatPolarity1\" text=\"Unipolar\"") != std::string::npos,
           vText.substr(0, 400));
    auto vagain = DecodePatch("juce-xml", venc, error);
    Expect("vaporizer2 item", vagain && ReadItem(*vpp, *vagain, "modulations", 0)["destination"] == "Filter1Cutoff" && ItemMatches(*vpp, *vagain, ve, 0));
    ItemEdit vclear;
    vclear.collection = "modulations";
    vclear.index = 0;
    vclear.clear = true;
    Expect("vaporizer2 clear", EditCollection(*vpp, *vagain, vclear, index, error) && DescribePatch(*vpp, *vagain)["collections"]["modulations"]["free"] == 16, error);

    // u-he (TyrellN6 here): the .h2p text, with a length header in VST3 and without in CLAP, then
    // NULs; the packed data after "// Section for ugly..." is kept as it is and not read
    const std::string h2p = "#pgm=initialize.h2p\n#AM=TyrellN6\n#Vers=30000\n#Endian=little\n#nm=4\n#ms=none\n#ms=ModWhl\n#ms=LFO1\n#ms=LFO2\n"
                            "#nv=1\n#mv=Gate\n#cm=main\nCcOp=100.00\n#Chrs1=1\n"
                            "#cm=PCore\nMMT1=none:assigned\nMMS1=0\nMMD1=0.00\nMMVS1=0\nMMVD1=0.00\nMMT2=none:assigned\nMMS2=0\nMMD2=0.00\nMMVS2=0\nMMVD2=0.00\n"
                            "#cm=LFO1\nSync=2\nRate=0.00\n#cm=Tyrell\nSync=0.00\nCutoff=150.00\nRes=0.00\n\n\n\n"
                            "// Section for ugly compressed binary Data\n// DON'T TOUCH THIS\n\n$$$$12\n?abc:Cutoff=1\n";
    const std::string uclap = h2p + std::string(2, '\0');
    std::string uvst3;
    for (int i = 0; i < 4; ++i) uvst3 += static_cast<char>(uint32_t(uclap.size()) >> (8 * i));
    uvst3 += uclap;
    host::PluginDesc tyrell;
    tyrell.format = host::Format::Clap;
    tyrell.id = "com.u-he.TyrellN6";
    const SynthProfile* up = MatchProfile(profiles, tyrell);
    Expect("tyrelln6 matched", up && up->id == "tyrelln6" && up->j.value("container", "") == "u-he");
    if (!up) return 1;
    for (const std::string* form : std::vector<const std::string*>{&uclap, &uvst3})
    {
        auto u = DecodePatch("u-he", Bytes(*form), error);
        Expect("u-he decodes", u && u->Container() == "u-he", error);
        if (!u) return 1;
        Expect("u-he round trip", u->Encode() == Bytes(*form));
        Expect("u-he auto decode", DecodePatch("", Bytes(*form), error) && DecodePatch("", Bytes(*form), error)->Container() == "u-he");
        Expect("u-he not xml", !DecodePatch("juce-xml", Bytes(*form), error) && !DecodePatch("json", Bytes(*form), error));
        json uv;
        Expect("u-he header", u->Get("#pgm", uv) && uv == "initialize.h2p" && u->Get("#Vers", uv) && uv == 30000);
        Expect("u-he section key", u->Get("Tyrell/Cutoff", uv) && uv == 150.0 && u->Get("PCore/MMT1", uv) && uv == "none:assigned" &&
                                       u->Get("LFO1/Sync", uv) && uv == 2 && u->Get("Tyrell/Sync", uv) && uv == 0.0 && u->Get("main/#Chrs1", uv) && uv == 1);
        Expect("u-he absent", !u->Get("Tyrell/Nope", uv) && !u->Get("Nope/Cutoff", uv) && !u->Get("#nope", uv) && !u->Get("Cutoff", uv));
        Expect("u-he packed data not read", !u->Get("Tyrell/?abc:Cutoff", uv) && u->Dump("", 100000).find("$$$$") == std::string::npos &&
                                                u->Dump("", 100000).find("packed data") != std::string::npos,
               u->Dump("", 100000));
        Expect("u-he no meta", u->Get("@Author", uv) && uv == "" && !u->Get("@Not a key", uv));
        Expect("u-he sources list", u->List("#ms") == std::vector<std::string>{"none", "ModWhl", "LFO1", "LFO2"});
        Expect("u-he dump section", u->Dump("Tyrell", 1000) == "#cm=Tyrell\nSync=0.00\nCutoff=150.00\nRes=0.00\n\n\n\n", u->Dump("Tyrell", 1000));
        std::string h2pText;
        std::vector<uint8_t> back;
        Expect("u-he text", UheStateText(Bytes(*form), h2pText) && h2pText == h2p && UheStateLike(Bytes(*form), h2pText, back) && back == Bytes(*form));

        d = DescribePatch(*up, *u);
        Expect("u-he describe", d["fields"]["name"] == "initialize.h2p" && d["fields"]["author"] == "" && d["synth_version"] == 30000 &&
                                    d["collections"]["matrix"]["free"] == 2,
               d.dump());
        ItemEdit ue;
        ue.collection = "matrix";
        ue.set = {{"source", "LFO1"}, {"target", "Tyrell:Cutoff"}, {"depth", 40}};
        Expect("u-he add route", EditCollection(*up, *u, ue, index, error) && index == 0, error);
        ItemEdit ubad;
        ubad.collection = "matrix";
        ubad.set = {{"source", "LFO1"}, {"target", "Foo:Bar"}};
        Expect("u-he unknown target", !EditCollection(*up, *u, ubad, index, error));
        ubad.set = {{"source", "LFO9"}, {"target", "Tyrell:Res"}};
        Expect("u-he unknown source", !EditCollection(*up, *u, ubad, index, error));
        Expect("u-he number formats", u->Set("Tyrell/Res", 55.1) && u->Set("LFO1/Sync", 3) && !u->Set("Tyrell/Res", "a\nb") && u->Set("#pgm", "My Bass"));
        // the browser fields: a meta block after #pgm, with u-he's escapes
        Expect("u-he add meta", u->Set("@Author", "me") && u->Set("@Description", "line 1\nit's \"x\""));
        const auto uenc = u->Encode();
        std::string utext;
        Expect("u-he encoded text", UheStateText(uenc, utext), "");
        Expect("u-he edits in place",
               utext.find("#pgm=My Bass\n/*@Meta\n\nAuthor:\n'me'\n\nDescription:\n'line 1\\r\\nit\\'s \\\"x\\\"'\n\n*/\n\n#AM=TyrellN6\n") == 0 &&
                   utext.find("MMT1=Tyrell:Cutoff\nMMS1=2\nMMD1=40.00\n") != std::string::npos && utext.find("Res=55.10\n") != std::string::npos &&
                   utext.find("#cm=LFO1\nSync=3\n") != std::string::npos && utext.find("$$$$12\n?abc:Cutoff=1\n") != std::string::npos,
               utext);
        if (form == &uvst3)
            Expect("u-he length header", uenc.size() > 4 && (uint32_t(uenc[0]) | uint32_t(uenc[1]) << 8 | uint32_t(uenc[2]) << 16 | uint32_t(uenc[3]) << 24) == uenc.size() - 4);
        else
            Expect("u-he no length header", uenc[0] == '#' && uenc.size() == utext.size() + 2 && uenc.back() == 0);
        auto uagain = DecodePatch("u-he", uenc, error);
        Expect("u-he meta read back", uagain && uagain->Get("@Description", uv) && uv == "line 1\nit's \"x\"" && uagain->Get("@Author", uv) && uv == "me");
        Expect("u-he route read back", uagain && ReadItem(*up, *uagain, "matrix", 0)["target"] == "Tyrell:Cutoff" &&
                                           ReadItem(*up, *uagain, "matrix", 0)["source"] == "LFO1" && ItemMatches(*up, *uagain, ue, 0));
        Expect("u-he meta replaced", uagain && uagain->Set("@Author", "you") && uagain->Set("@Categories", "Bass:Synth") && uagain->Get("@Author", uv) &&
                                         uv == "you" && uagain->Get("@Categories", uv) && uv == "Bass:Synth" && uagain->Get("@Description", uv) &&
                                         uv == "line 1\nit's \"x\"");
        ItemEdit uclear;
        uclear.collection = "matrix";
        uclear.index = 0;
        uclear.clear = true;
        Expect("u-he clear", uagain && EditCollection(*up, *uagain, uclear, index, error) && DescribePatch(*up, *uagain)["collections"]["matrix"]["free"] == 2,
               error);
    }
    // a meta block that is there: values with u-he's escapes, a field added before its end
    {
        const std::string withMeta = "#pgm=Abc.h2p\n/*@Meta\n\nAuthor:\n'Viktor'\n\nDescription:\n'Nasty\\r\\nbass. It\\'s'\n\n*/\n\n#AM=TyrellN6\n#cm=main\nCcOp=100.00\n";
        auto m = DecodePatch("u-he", Bytes(withMeta + std::string(2, '\0')), error);
        json mv;
        Expect("u-he meta", m && m->Get("@Author", mv) && mv == "Viktor" && m->Get("@Description", mv) && mv == "Nasty\nbass. It's", error);
        Expect("u-he meta add", m && m->Set("@Usage", "MW = vibrato") && m->Get("@Usage", mv) && mv == "MW = vibrato" &&
                                    m->Dump("@Meta", 1000).find("'Nasty\\r\\nbass. It\\'s'\n\nUsage:\n'MW = vibrato'\n\n*/") != std::string::npos,
               m ? m->Dump("@Meta", 1000) : "");
        Expect("u-he not a patch", !DecodePatch("u-he", Bytes("#AM=x\nno sections"), error) && !DecodePatch("u-he", Bytes("hello"), error));
    }
    // Podolski's arpeggiator steps and Zebralette 3's matrix rows: same decoder, their own profiles
    {
        host::PluginDesc pod;
        pod.format = host::Format::Vst3;
        pod.id = "D39D5B69D6AF42FA12345678506F646F";
        host::PluginDesc zeb;
        zeb.format = host::Format::Clap;
        zeb.id = "com.u-he.Zebralette3";
        const SynthProfile* pp = MatchProfile(profiles, pod);
        const SynthProfile* zp = MatchProfile(profiles, zeb);
        Expect("u-he profiles matched", pp && pp->id == "podolski" && zp && zp->id == "zebralette3");
        if (!pp || !zp) return 1;
        std::string vcc = "#pgm=initialize.h2p\n#AM=Podolski\n#Vers=10203\n#ms=none\n#ms=ArpModulator\n#cm=VCC\nMode=3\nArLL=16\n";
        for (int n = 1; n <= 16; ++n)
        {
            const std::string k = std::to_string(n);
            vcc += "Agte" + k + "=2\nAtrp" + k + "=0\nAvoc" + k + "=1\nAmul" + k + "=1\nAmod" + k + "=0\nAMDpt" + k + "=0.00\n";
        }
        auto pd = DecodePatch("u-he", Bytes(vcc), error);
        Expect("podolski decodes", pd != nullptr, error);
        if (!pd) return 1;
        Expect("podolski steps", DescribePatch(*pp, *pd)["collections"]["arp_steps"]["items"].size() == 16 &&
                                     ReadItem(*pp, *pd, "arp_steps", 0)["note"] == "next" && ReadItem(*pp, *pd, "arp_steps", 0)["gate"] == 2);
        ItemEdit step;
        step.collection = "arp_steps";
        step.index = 1;
        step.set = {{"note", "last"}, {"transpose", 7}, {"gate", "legato"}, {"length", 2}};
        Expect("podolski step edit", EditCollection(*pp, *pd, step, index, error) && index == 1, error);
        step.set = {{"transpose", 13}};
        Expect("podolski step range", !EditCollection(*pp, *pd, step, index, error));
        const auto penc = pd->Encode();
        const std::string ptext(penc.begin(), penc.end());
        Expect("podolski step text", ptext.find("Agte2=5\nAtrp2=7\nAvoc2=1\nAmul2=2\nAmod2=3\n") != std::string::npos, ptext.substr(0, 600));

        std::string mm = "#pgm=initialize.h2p\n#AM=Zebralette3\n#Vers=1\n#ms=none\n#ms=ModWhl\n#ms=LFO 1\n";
        for (int n = 1; n <= 6; ++n)
            mm += "#cm=MM" + std::to_string(n) +
                  "\nActive=1\nSource=0\nVia=0\nDest1=none:assigned\nDepth1=0.00\nCurve1=2\nDest2=none:assigned\nDepth2=0.00\nCurve2=2\n";
        mm += "#cm=OSC1\nPitch=0.00\n";
        auto zd = DecodePatch("u-he", Bytes(mm), error);
        Expect("zebralette decodes", zd != nullptr, error);
        if (!zd) return 1;
        Expect("zebralette all free", DescribePatch(*zp, *zd)["collections"]["matrix"]["free"] == 6);
        ItemEdit row;
        row.collection = "matrix";
        row.set = {{"source", "LFO 1"}, {"target_1", "OSC1:Pitch"}, {"depth_1", 24}, {"target_2", "MM1:Depth1"}, {"depth_2", -10.5}};
        Expect("zebralette add row", EditCollection(*zp, *zd, row, index, error) && index == 0, error);
        const auto zenc = zd->Encode();
        const std::string ztext(zenc.begin(), zenc.end());
        Expect("zebralette row text",
               ztext.find("#cm=MM1\nActive=1\nSource=2\nVia=0\nDest1=OSC1:Pitch\nDepth1=24.00\nCurve1=2\nDest2=MM1:Depth1\nDepth2=-10.50\n") != std::string::npos,
               ztext.substr(0, 500));
        Expect("zebralette free after", DescribePatch(*zp, *DecodePatch("u-he", zenc, error))["collections"]["matrix"]["free"] == 5);

        // BazilleCM: cables are socket codes in the inputs' keys, the sequencer's 8 snapshots are V<snapshot>_<step>
        host::PluginDesc baz;
        baz.format = host::Format::Vst3;
        baz.id = "D39D5B69D6AF42FA123456787542434D";
        const SynthProfile* bp = MatchProfile(profiles, baz);
        Expect("bazille matched", bp && bp->id == "bazillecm");
        if (!bp) return 1;
        std::string bz = "#pgm=initialize.h2p\n#AM=BazilleCM\n#Vers=10006\n#ms=none\n#ms=ModWhl\n#ms=LFO1 Sqr\n#nv=2\n#mv=Gate\n#mv=Env1\n"
                         "#cm=PhsIV\nOutSrc1=8\nInvSrc1=0\n#cm=Osc1\nPMSrc=0\nPMDpt=0.00\nPDWv1=0\nPDWv2=0\nFType=0\n"
                         "#cm=Osc2\nPMSrc=0\nPMDpt=0.00\nPDWv1=0\nPDWv2=0\nFType=0\n#cm=VCA1\nVCA=1\nPanSrc=0\nPanDpt=0.00\n#cm=Seq1\n";
        for (int r = 1; r <= 8; ++r)
            for (int k = 1; k <= 16; ++k) bz += "V" + std::to_string(r) + "_" + std::to_string(k) + "=0.00\n";
        auto bd = DecodePatch("u-he", Bytes(bz), error);
        Expect("bazille decodes", bd != nullptr, error);
        if (!bd) return 1;
        Expect("bazille reads cables", ReadItem(*bp, *bd, "processors", 0)["output_1"] == "Osc1" && ReadItem(*bp, *bd, "oscillators", 1)["wave_2"] == "Same" &&
                                           ReadItem(*bp, *bd, "outputs", 0)["envelope"] == "Env1",
               ReadItem(*bp, *bd, "processors", 0).dump());
        ItemEdit cable;
        cable.collection = "oscillators";
        cable.index = 0;
        cable.set = {{"phase_mod", "Multiple1"}, {"phase_mod_depth", 40}, {"wave_1", "Square"}, {"wave_2", "Res III"}, {"fractal_window", "Tri"}};
        Expect("bazille cable edit", EditCollection(*bp, *bd, cable, index, error), error);
        cable.set = {{"phase_mod", "Osc3"}};
        Expect("bazille refuses a socket BazilleCM lacks", !EditCollection(*bp, *bd, cable, index, error));
        cable.set = {{"wave_1", "Same"}};
        Expect("bazille refuses Same on wave 1", !EditCollection(*bp, *bd, cable, index, error));
        ItemEdit proc;
        proc.collection = "processors";
        proc.index = 0;
        proc.set = {{"inverter", "S&H1"}};
        Expect("bazille processor input", EditCollection(*bp, *bd, proc, index, error), error);
        ItemEdit snap;
        snap.collection = "snapshots";
        snap.index = 2;
        snap.set = {{"step_5", 24}, {"step_16", -100}};
        Expect("bazille snapshot step", EditCollection(*bp, *bd, snap, index, error), error);
        snap.set = {{"step_1", 101}};
        Expect("bazille step range", !EditCollection(*bp, *bd, snap, index, error));
        ItemEdit out;
        out.collection = "outputs";
        out.index = 0;
        out.set = {{"envelope", "Gate"}, {"pan_mod", "LFO1 Sqr"}, {"pan", 80}};
        Expect("bazille output", EditCollection(*bp, *bd, out, index, error), error);
        out.set = {{"pan_mod", "LFO2 Sqr"}};
        Expect("bazille refuses an unknown source", !EditCollection(*bp, *bd, out, index, error));
        const auto benc = bd->Encode();
        const std::string btext(benc.begin(), benc.end());
        Expect("bazille text",
               btext.find("#cm=PhsIV\nOutSrc1=8\nInvSrc1=55\n#cm=Osc1\nPMSrc=16\nPMDpt=40.00\nPDWv1=1\nPDWv2=8\nFType=2\n#cm=Osc2\nPMSrc=0\n") !=
                       std::string::npos &&
                   btext.find("#cm=VCA1\nVCA=0\nPanSrc=2\nPanDpt=80.00\n") != std::string::npos && btext.find("\nV3_5=24.00\n") != std::string::npos &&
                   btext.find("\nV3_16=-100.00\n") != std::string::npos && btext.find("\nV2_5=0.00\n") != std::string::npos,
               btext.substr(0, 500));
    }

    // Surge XT: a 32-byte header (the XML's size, then six wavetable sizes), the patch XML, the
    // wavetables; routes are <modrouting> inside their destination parameter
    host::PluginDesc surge;
    surge.format = host::Format::Clap;
    surge.id = "org.surge-synth-team.surge-xt";
    const SynthProfile* sp = MatchProfile(profiles, surge);
    Expect("surge matched", sp && sp->id == "surge-xt");
    if (!sp) return 1;
    const std::string sxml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\" ?><patch revision=\"24\"><meta name=\"Clav\" category=\"Keys\" "
        "comment=\"\" author=\"me\" license=\"\"><tags /></meta><parameters><volume type=\"2\" value=\"-2.0\" />"
        "<a_osc1_type type=\"0\" value=\"0\" />"
        "<a_filter1_cutoff type=\"2\" value=\"-14.3\" extend_range=\"0\"><modrouting source=\"6\" depth=\"34.42502\" muted=\"0\" source_index=\"0\" />"
        "</a_filter1_cutoff><a_pitch type=\"2\" value=\"0.0\" /><a_filter1_resonance type=\"2\" value=\"0.3\" /></parameters>"
        "<extra><lfo /></extra></patch>";
    std::string sstate = "sub3";
    for (int i = 0; i < 4; ++i) sstate += static_cast<char>(uint32_t(sxml.size()) >> (8 * i));
    const uint32_t wt = 3; // osc 1 of scene A has a wavetable of 3 bytes here
    for (int i = 0; i < 4; ++i) sstate += static_cast<char>(wt >> (8 * i));
    sstate += std::string(20, '\0');
    sstate += sxml + "WT!";
    auto sdoc = DecodePatch("surge", Bytes(sstate), error);
    Expect("surge decode", sdoc && sdoc->Container() == "surge", error);
    if (!sdoc) return 1;
    Expect("surge auto decode", DecodePatch("", Bytes(sstate), error) != nullptr);
    Expect("surge not juce", DecodePatch("juce-xml", Bytes(sstate), error) == nullptr);
    Expect("surge round trip", sdoc->Encode() == Bytes(sstate));
    json sv;
    Expect("surge field", sdoc->Get("meta@name", sv) && sv == "Clav");
    json sd = DescribePatch(*sp, *sdoc, {true, "", false});
    const json& routes = sd["collections"]["modulations"];
    Expect("surge one route", routes["count"] == 1 && routes["items"][0]["source"] == "mod_wheel" &&
                                  routes["items"][0]["destination"] == "a_filter1_cutoff" && std::fabs(routes["items"][0]["depth"].get<double>() - 34.42502) < 1e-6,
           routes.dump());
    const json& dests = sd["vocabularies"]["destinations"];
    Expect("surge destinations: continuous parameters only",
           dests.size() == 4 && std::find(dests.begin(), dests.end(), json("a_osc1_type")) == dests.end(), dests.dump());

    // add a route to a parameter without routes: <a_pitch ... /> opens up
    ItemEdit se;
    se.collection = "modulations";
    se.set = {{"destination", "a_pitch"}, {"source", "LFO_1"}, {"depth", 0.5}};
    Expect("surge add", EditCollection(*sp, *sdoc, se, index, error), error);
    auto senc = sdoc->Encode();
    std::string stext(senc.begin(), senc.end());
    const uint32_t sl = uint32_t(senc[4]) | uint32_t(senc[5]) << 8 | uint32_t(senc[6]) << 16 | uint32_t(senc[7]) << 24;
    Expect("surge header length", sl == senc.size() - 32 - 3 && stext.substr(stext.size() - 3) == "WT!" && senc[8] == 3);
    Expect("surge route written",
           stext.find("<a_pitch type=\"2\" value=\"0.0\"><modrouting source=\"17\" depth=\"0.5\" muted=\"0\" source_index=\"0\" /></a_pitch>") !=
               std::string::npos,
           stext.substr(stext.find("<a_pitch"), 160));
    auto sagain = DecodePatch("surge", senc, error);
    Expect("surge reads its route", sagain && ItemMatches(*sp, *sagain, se, index) && ReadItem(*sp, *sagain, "modulations", index)["source"] == "lfo_1");
    // the same destination and source again changes that route
    se.set["depth"] = -2.5;
    int sameIndex = -1;
    Expect("surge same route changes", EditCollection(*sp, *sdoc, se, sameIndex, error) && sameIndex == index &&
                                           ReadItem(*sp, *sdoc, "modulations", sameIndex)["depth"] == -2.5 &&
                                           DescribePatch(*sp, *sdoc)["collections"]["modulations"]["count"] == 2,
           error);
    // a second route in a parameter that has one; then move it to another destination
    ItemEdit s2;
    s2.collection = "modulations";
    s2.set = {{"destination", "a_filter1_cutoff"}, {"source", "velocity"}, {"depth", 12}};
    Expect("surge second route", EditCollection(*sp, *sdoc, s2, index, error) && ReadItem(*sp, *sdoc, "modulations", index)["source"] == "velocity", error);
    ItemEdit mv;
    mv.collection = "modulations";
    mv.index = index;
    mv.set = {{"destination", "a_filter1_resonance"}};
    Expect("surge move", EditCollection(*sp, *sdoc, mv, index, error) && ReadItem(*sp, *sdoc, "modulations", index)["destination"] == "a_filter1_resonance" &&
                             ReadItem(*sp, *sdoc, "modulations", index)["depth"] == 12,
           error);
    // remove the first route; the mod wheel one is gone, the others stay
    const json first = ReadItem(*sp, *sdoc, "modulations", 0);
    ItemEdit rm;
    rm.collection = "modulations";
    rm.index = 0;
    rm.clear = true;
    Expect("surge remove", EditCollection(*sp, *sdoc, rm, index, error) && !ItemPresent(*sp, *sdoc, "modulations", first) &&
                               DescribePatch(*sp, *sdoc)["collections"]["modulations"]["count"] == 2,
           error);
    // what does not fit
    ItemEdit sbad;
    sbad.collection = "modulations";
    sbad.set = {{"destination", "a_osc1_type"}, {"source", "lfo_1"}, {"depth", 1}};
    Expect("surge stepped destination refused", !EditCollection(*sp, *sdoc, sbad, index, error));
    sbad.set = {{"destination", "a_pitch"}, {"source", "nope"}, {"depth", 1}};
    Expect("surge unknown source refused", !EditCollection(*sp, *sdoc, sbad, index, error));
    sbad.set = {{"destination", "a_pitch"}, {"depth", 1}};
    Expect("surge route needs a source", !EditCollection(*sp, *sdoc, sbad, index, error) && error.find("source") != std::string::npos, error);
    Expect("surge element dump", sdoc->Dump("a_filter1_resonance", 1000, 0).find("<modrouting source=\"1\"") != std::string::npos,
           sdoc->Dump("a_filter1_resonance", 1000, 0));
    Expect("surge set value", sdoc->Set("a_pitch@value", 1.5) && sdoc->Get("a_pitch@value", sv) && sv == 1.5);

    // profiles from sample.cloud (GET /v1/synth-profiles) replace the built-in ones by id and add
    // new synths; those this Chameleon cannot read are skipped
    Expect("version order", VersionAtLeast("0.1.13", "0.1.13") && VersionAtLeast("0.2.0", "0.1.13") && !VersionAtLeast("0.1.12", "0.1.13") &&
                                VersionAtLeast("1.0.0", "0.9.9") && !VersionAtLeast("0.1.9", "0.1.10"));
    Expect("no server profiles yet", ServerProfilesAge() < 0);
    json served = {{"object", "synth_profiles"},
                   {"profiles",
                    json::array({{{"schema", 1}, {"id", "ob-xf"}, {"title", "OB-Xf"}, {"container", "juce-xml"}, {"match", {{"clap", {"org.surge-synth-team.OB-Xf"}}}}},
                                 {{"schema", 1}, {"id", "surge-xt"}, {"title", "Surge XT (server)"}, {"container", "surge"}, {"requires", {{"chameleon", "0.1.13"}}},
                                  {"match", {{"clap", {"org.surge-synth-team.surge-xt"}}}}},
                                 {{"schema", 1}, {"id", "uhe"}, {"container", "u-he-text"}, {"match", {{"clap", {"com.u-he.x"}}}}},
                                 {{"schema", 1}, {"id", "future"}, {"container", "json"}, {"requires", {{"chameleon", "9.0.0"}}}, {"match", {{"clap", {"a.b"}}}}},
                                 {{"schema", 2}, {"id", "v2"}}})}};
    std::vector<std::string> skipped;
    Expect("server profiles taken", RememberServerProfiles(served, "0.1.13", true, &skipped) == 2 && skipped.size() == 3, json(skipped).dump());
    Expect("server profiles age", ServerProfilesAge() >= 0 && ServerProfilesAge() < 5);
    const auto merged = LoadProfiles("", &problems);
    host::PluginDesc obxf;
    obxf.format = host::Format::Clap;
    obxf.id = "org.surge-synth-team.OB-Xf";
    const SynthProfile* mo = MatchProfile(merged, obxf);
    const SynthProfile* ms = MatchProfile(merged, surge);
    Expect("server profile adds a synth", merged.size() == 9 && mo && mo->source == "sample.cloud");
    Expect("server profile replaces the built-in", ms && ms->title == "Surge XT (server)" && ms->source == "sample.cloud");
    // an older Chameleon skips what needs a newer one; the disk cache never replaces a fresh answer
    skipped.clear();
    Expect("older chameleon skips", RememberServerProfiles(served, "0.1.12", false, &skipped) == 1 && skipped.size() == 4, json(skipped).dump());
    Expect("cache keeps the fresh answer", MatchProfile(LoadProfiles(""), surge)->title == "Surge XT (server)");
    // a u-he profile needs the Chameleon that has the decoder
    json uheServed = {{"profiles", json::array({{{"schema", 1}, {"id", "diva"}, {"container", "u-he"}, {"requires", {{"chameleon", "0.1.16"}}},
                                                  {"match", {{"clap", {"com.u-he.Diva"}}}}}})}};
    skipped.clear();
    Expect("u-he profile skipped by 0.1.15", RememberServerProfiles(uheServed, "0.1.15", true, &skipped) == 0 && skipped.size() == 1, json(skipped).dump());
    skipped.clear();
    Expect("u-he profile taken by 0.1.16", RememberServerProfiles(uheServed, "0.1.16", true, &skipped) == 1 && skipped.empty(), json(skipped).dump());

    // the type check before a JSON state goes to a synth
    auto bytes = [](std::string s) { s.push_back(0); return std::vector<uint8_t>(s.begin(), s.end()); };
    const auto now = bytes(R"({"name":"A","settings":{"osc_1_tune":0.1,"on":1.0,"modulations":[{"source":"lfo_1"}],"lfos":[{"points":[0.0,1.0]}]}})");
    auto check = [&](const char* settings) { return CheckStateTypes(now, bytes(std::string(R"({"settings":)") + settings + "}")); };
    Expect("types: the same", CheckStateTypes(now, now).empty());
    Expect("types: null for a number", check(R"({"osc_1_tune":null})") == "invalid value at /settings/osc_1_tune: expected a number, got null", check(R"({"osc_1_tune":null})"));
    Expect("types: text for a number", check(R"({"osc_1_tune":"1"})") == "invalid value at /settings/osc_1_tune: expected a number, got text");
    Expect("types: number for a list", check(R"({"modulations":5})") == "invalid value at /settings/modulations: expected a list, got a number");
    Expect("types: null in a list", check(R"({"lfos":[{"points":[0.5,null]}]})") == "invalid value at /settings/lfos/0/points/1: expected a number, got null", check(R"({"lfos":[{"points":[0.5,null]}]})"));
    Expect("types: new keys, switches and empty lists pass", check(R"({"extra":"x","on":true,"modulations":[],"osc_1_tune":2})").empty());
    Expect("types: broken JSON", !CheckStateTypes(now, bytes("{\"settings\":")).empty());
    Expect("types: other states pass", CheckStateTypes({'V', 'C', '2'}, {'x'}).empty());

    if (g_failed) return 1;
    std::printf("synth_profile: all passed\n");
    return 0;
}
