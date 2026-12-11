// patch_info_test: ReadPatchInfo on state shapes of real synths. Exit code 0 when all pass.

#include "patch_info.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{

int g_failed = 0;

std::vector<uint8_t> Bytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

void Expect(const char* what, const std::string& got, const std::string& want)
{
    if (got == want) return;
    std::printf("FAIL %s: got \"%s\", want \"%s\"\n", what, got.c_str(), want.c_str());
    ++g_failed;
}

} // namespace

int main()
{
    using scc::ReadPatchInfo;

    // Vital: a binary prefix, then JSON with sorted keys; wavetables carry "author" keys of their own
    {
        const auto p = ReadPatchInfo(Bytes(std::string("fT\x12\0", 4) +
                                           R"({"author":"afro","comments":"Macro 1 to wob it\nMacro 2 \"morphs\"","macro1":"WOB",)"
                                           R"("preset_name":"Simple Acid Lead","preset_style":"Lead","settings":{"wavetables":[{"author":"Matt Tytel"}]}})"));
        Expect("vital name", p.name, "Simple Acid Lead");
        Expect("vital author", p.author, "afro");
        Expect("vital category", p.category, "Lead");
        Expect("vital comment", p.comment, "Macro 1 to wob it\nMacro 2 \"morphs\"");
    }
    // Vital after a preset applied as state: no name, the rest is still there
    {
        const auto p = ReadPatchInfo(Bytes(R"({"author":"afro","comments":"","preset_name":"","preset_style":"Bass","settings":{}})"));
        Expect("vital unnamed name", p.name, "");
        Expect("vital unnamed author", p.author, "afro");
        Expect("vital unnamed category", p.category, "Bass");
    }
    // Surge XT: the patch's XML <meta>
    {
        const auto p = ReadPatchInfo(Bytes(R"(<?xml version="1.0"?><patch revision="24"><meta name="Acid &amp; Bass" category="Basses" )"
                                           R"(comment="A squelchy line" author="Surge Synth Team" license="GPL-3.0"/><parameters/></patch>)"));
        Expect("surge name", p.name, "Acid & Bass");
        Expect("surge author", p.author, "Surge Synth Team");
        Expect("surge category", p.category, "Basses");
        Expect("surge comment", p.comment, "A squelchy line");
    }
    // a JUCE ValueTree attribute holding a file path
    {
        const auto p = ReadPatchInfo(Bytes(R"(VC2!...<STATE presetName="C:\Presets\Leads\Big Saw.xml" gain="0.5"/>)"));
        Expect("path name", p.name, "Big Saw");
    }
    // placeholders say nothing about the sound
    {
        const auto p = ReadPatchInfo(Bytes(R"(<patch><meta name="Init Saw"/></patch>)"));
        Expect("init saw", p.name, "Init Saw");
        const auto q = ReadPatchInfo(Bytes(R"({"preset_name":"Init","preset_style":""})"));
        Expect("init", q.name, "");
    }
    // "name" must not match inside another attribute
    {
        const auto p = ReadPatchInfo(Bytes(R"(<STATE filename="x.wav" displayname="Osc"/>)"));
        Expect("no name", p.name, "");
    }

    // WritePatchName: JSON (Vital), a JUCE state block, plain XML; a binary state stays as it is
    {
        auto st = Bytes(R"({"author":"a","comments":"","preset_name":"Old \"one\"","settings":{"x":1}})");
        Expect("write json", scc::WritePatchName(st, "New \"Lead\"") ? "ok" : "no", "ok");
        Expect("json name", ReadPatchInfo(st).name, "New \"Lead\"");
        Expect("json rest", std::string(st.begin(), st.end()).substr(0, 32), R"({"author":"a","comments":"","pre)");

        const std::string xml = R"(<?xml version="1.0"?> <S presetName="Old" a="1"/>)";
        std::vector<uint8_t> block = {'V', 'C', '2', '!', uint8_t(xml.size() + 1), 0, 0, 0};
        block.insert(block.end(), xml.begin(), xml.end());
        block.push_back(0);
        block.push_back('T'); // something after the block
        Expect("write block", scc::WritePatchName(block, "Bass & Co") ? "ok" : "no", "ok");
        Expect("block name", ReadPatchInfo(block).name, "Bass & Co");
        const std::string text(block.begin() + 8, block.end());
        Expect("block length", std::to_string(block[4]), std::to_string(std::strlen(text.c_str()) + 1));
        Expect("block tail", std::string(1, char(block.back())), "T");

        auto plain = Bytes(R"(<Prog patchName="A"/>)");
        Expect("write xml", scc::WritePatchName(plain, "B") ? "ok" : "no", "ok");
        Expect("xml name", ReadPatchInfo(plain).name, "B");

        auto surge = Bytes(std::string("sub3\x10\0\0\0<patch><meta name=\"A\"/></patch>", 41));
        const auto before = surge;
        Expect("binary untouched", scc::WritePatchName(surge, "B") ? "changed" : "kept", "kept");
        Expect("binary bytes", surge == before ? "same" : "differ", "same");
    }

    if (g_failed == 0) std::printf("patch_info: all passed\n");
    return g_failed == 0 ? 0 : 1;
}
