// Synths Chameleon installs: what of the server's list is accepted, and which files of an unpacked
// archive go where.

#include "synth_build.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <fstream>
#include <functional>
#include <sstream>

namespace fs = std::filesystem;
using namespace scc;
using nlohmann::json;

namespace
{
int g_failures = 0;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::fprintf(stderr, "FAILED: %s\n", what);
    ++g_failures;
}

fs::path g_root;
fs::path TestFolder(const fs::path& m)
{
    const auto e = m.extension();
    return e == ".clap" ? g_root / "to" / "CLAP" : e == ".vst3" ? g_root / "to" / "VST3" : fs::path();
}

void Put(const fs::path& p, const std::string& text)
{
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}
std::string Get(const fs::path& p)
{
    std::stringstream ss;
    ss << std::ifstream(p, std::ios::binary).rdbuf();
    return ss.str();
}

json Good()
{
    return json::array({{{"os", "macos"}, {"kind", "installer"}, {"version", "1"}, {"license", "MIT"},
                         {"files", {{{"url", "https://github.com/a/b/releases/download/v1/x.dmg"}, {"size", 5}, {"sha256", std::string(64, 'b')}}}}},
                        {{"os", "windows"}, {"kind", "plugins"}, {"version", "1.2"}, {"license", "GPL-3.0"},
                         {"files", {{{"url", "https://github.com/a/b/releases/download/v1/x.zip"}, {"size", 10}, {"sha256", std::string(64, 'a')}},
                                    {{"url", "https://github.com/a/b/releases/download/v1/y.zip"}, {"size", 20}, {"sha256", std::string(64, 'c')}}}}}});
}

void TestParse()
{
    const auto w = ParseSynthBuild(Good(), "windows", false);
    Check(w && w->files.size() == 2 && !w->installer && w->Size() == 30 && w->version == "1.2" && w->license == "GPL-3.0", "the Windows build");
    const auto m = ParseSynthBuild(Good(), "macos", false);
    Check(m && m->installer && m->files.size() == 1, "the macOS build");
    Check(!ParseSynthBuild(Good(), "linux", false), "no build for Linux");
    Check(!ParseSynthBuild(json(), "windows", false) && !ParseSynthBuild(json::object(), "windows", false), "no list");

    const auto refused = [](const char* what, const std::function<void(json&)>& change, bool local = false) {
        json j = Good();
        change(j[1]);
        Check(!ParseSynthBuild(j, "windows", local), what);
    };
    const auto url = [](const char* u) { return [u](json& b) { b["files"][1]["url"] = u; }; };
    refused("another host", url("https://example.com/x.zip"));
    refused("a host that starts like GitHub", url("https://github.com.example.com/x.zip"));
    refused("plain http", url("http://github.com/x.zip"));
    refused("a file of this computer, from sample.cloud", url("http://127.0.0.1:8798/x.zip"));
    refused("not a zip", url("https://github.com/a/x.exe"));
    refused("a name with a query", url("https://github.com/a/x.zip?y=z.zip"));
    refused("a name that is an option", url("https://github.com/a/-x.zip"));
    refused("a name with a space", url("https://github.com/a/x y.zip"));
    refused("no hash", [](json& b) { b["files"][0].erase("sha256"); });
    refused("a short hash", [](json& b) { b["files"][0]["sha256"] = "abc"; });
    refused("no size", [](json& b) { b["files"][0].erase("size"); });
    refused("too large", [](json& b) { b["files"][0]["size"] = 5000000000LL; });
    refused("no files", [](json& b) { b["files"] = json::array(); });
    refused("a kind of a later version", [](json& b) { b["kind"] = "script"; });
    // the author's installer: one .exe on Windows, a disk image or a package on macOS, nothing else
    const auto installer = [](size_t at, const char* os, const char* url) {
        json j = Good();
        j[at]["kind"] = "installer";
        j[at]["files"] = json::array({{{"url", url}, {"size", 5}, {"sha256", std::string(64, 'b')}}});
        return ParseSynthBuild(j, os, false);
    };
    const auto exe = installer(1, "windows", "https://github.com/a/b/releases/download/v1/x-setup.exe");
    Check(exe && exe->installer && exe->files.size() == 1, "a Windows installer");
    Check(!installer(1, "windows", "https://github.com/a/x.dmg") && !installer(1, "windows", "https://github.com/a/x.msi") &&
              !installer(1, "windows", "https://github.com/a/x.bat") && !installer(1, "windows", "https://github.com/a/x.zip"),
          "no other kind of file on Windows");
    Check(!installer(1, "windows", "https://example.com/x.exe") && !installer(1, "windows", "http://127.0.0.1:8798/x.exe"), "nor from another host");
    Check(installer(0, "macos", "https://github.com/a/x.pkg").has_value() && !installer(0, "macos", "https://github.com/a/x.exe"), "a package on macOS, no .exe");
    refused("two installers", [](json& b) {
        b["kind"] = "installer";
        b["files"][0]["url"] = "https://github.com/a/x.exe";
        b["files"][1]["url"] = "https://github.com/a/y.exe";
    });
    json j = Good();
    j[1]["files"][0]["url"] = "http://127.0.0.1:8798/x.zip";
    Check(ParseSynthBuild(j, "windows", true).has_value(), "a development server's own file");
}

void TestPlace()
{
    g_root = fs::temp_directory_path() / "scc-synth-build-test";
    fs::remove_all(g_root);
    const fs::path from = g_root / "from";
    Put(from / "obxf" / "LICENSE", "l");
    Put(from / "obxf" / "Six Sines.clap", "clap");
    Put(from / "obxf" / "Six Sines.exe", "exe");
    Put(from / "obxf" / "A.vst3" / "Contents" / "x86_64-win" / "A.vst3", "vst3");
    Put(from / "obxf" / "A.vst3" / "Contents" / "Resources" / "r.txt", "res");
    Put(from / "__MACOSX" / "obxf" / "._Six Sines.clap", "junk");
    const auto found = FindPluginModules(from);
    Check(found.size() == 2, "a CLAP and a VST3 bundle, not what is inside it");
    std::vector<fs::path> placed;
    Check(PlacePluginModules(found, TestFolder, placed).empty() && placed.size() == 2, "both are placed");
    Check(Get(g_root / "to" / "CLAP" / "Six Sines.clap") == "clap", "the CLAP file");
    Check(Get(g_root / "to" / "VST3" / "A.vst3" / "Contents" / "Resources" / "r.txt") == "res", "the whole VST3 bundle");
    size_t entries = 0;
    for (const auto& e : fs::recursive_directory_iterator(g_root / "to")) entries += e.path().extension() == ".part";
    Check(entries == 0, "nothing half-written is left");

    // one of them is there: nothing is touched
    fs::remove_all(g_root / "to" / "VST3");
    Put(g_root / "to" / "CLAP" / "Six Sines.clap", "mine");
    Check(!PlacePluginModules(found, TestFolder, placed).empty() && placed.empty(), "a plug-in that is there is not replaced");
    Check(Get(g_root / "to" / "CLAP" / "Six Sines.clap") == "mine" && !fs::exists(g_root / "to" / "VST3" / "A.vst3"), "and the others are not added");

    // the second cannot be written: the first goes away again
    fs::remove_all(g_root / "to");
    Put(g_root / "to" / "CLAP", "a file where the folder goes");
    Check(!PlacePluginModules({found[1], found[0]}, TestFolder, placed).empty() && placed.empty(), "a folder that cannot be made");
    Check(!fs::exists(g_root / "to" / "VST3" / "A.vst3") && !fs::exists(g_root / "to" / "VST3" / "A.vst3.part"), "all or none");
    fs::remove_all(g_root);
}
} // namespace

int main()
{
    TestParse();
    TestPlace();
    if (!g_failures) std::printf("synth build: all checks passed\n");
    return g_failures ? 1 : 0;
}
