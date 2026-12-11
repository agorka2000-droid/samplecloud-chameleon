// synth_profile_test: the built-in profiles parse, and describe / edit work on state shaped like
// Vital's (JSON) and Odin 2's (a JUCE XML block). Exit code 0 when all pass.

#include "synth_profile.h"

#include <cmath>
#include <cstdio>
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

int main()
{
    try
    {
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
    Expect("built-in profiles", profiles.size() == 2 && problems.empty());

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

    if (g_failed) return 1;
    std::printf("synth_profile: all passed\n");
    return 0;
}
