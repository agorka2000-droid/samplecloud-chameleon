// Checks of src/mcp/listen.*: the audio sent to POST /v1/audio/analyze, the request with its retries
// and errors through a fake transport (no network), and the summary for the model.

#include "mcp/listen.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <stdexcept>
#include <string>

using nlohmann::json;
namespace sc = samplecloud;
using namespace scc;

namespace
{
int g_failures = 0;
#define CHECK(cond)                                                              \
    do                                                                           \
    {                                                                            \
        if (!(cond))                                                             \
        {                                                                        \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

uint32_t U32(const std::string& b, size_t at)
{
    return uint32_t(uint8_t(b[at])) | uint32_t(uint8_t(b[at + 1])) << 8 | uint32_t(uint8_t(b[at + 2])) << 16 | uint32_t(uint8_t(b[at + 3])) << 24;
}
uint16_t U16(const std::string& b, size_t at) { return uint16_t(uint8_t(b[at]) | uint8_t(b[at + 1]) << 8); }

/// Answers the queued responses in order and keeps the requests.
struct FakeTransport : sc::HttpTransport
{
    std::deque<sc::HttpResponse> replies;
    std::vector<sc::HttpRequest> requests;
    sc::Result<sc::HttpResponse> Execute(const sc::HttpRequest& rq, const sc::BodySink&, const std::atomic<bool>*) override
    {
        requests.push_back(rq);
        if (replies.empty()) throw std::logic_error("unexpected request");
        auto r = replies.front();
        replies.pop_front();
        return r;
    }
};

sc::HttpResponse Reply(int status, std::string body, sc::Headers headers = {})
{
    sc::HttpResponse r;
    r.status = status;
    r.body = std::move(body);
    r.headers = std::move(headers);
    return r;
}

std::string Header(const sc::HttpRequest& rq, const std::string& name)
{
    for (const auto& [k, v] : rq.headers)
        if (k == name) return v;
    return {};
}

void TestPrepare()
{
    // 2 s of a 440 Hz sine at 44.1 kHz, quiet, stereo: mono 48 kHz 16-bit, peak at -1 dBFS
    const int rate = 44100;
    std::vector<float> l(size_t(rate) * 2), r(l.size());
    for (size_t i = 0; i < l.size(); ++i) l[i] = r[i] = 0.1f * float(std::sin(2.0 * 3.14159265358979 * 440.0 * double(i) / rate));
    const auto p = listen::PrepareAudio(l, r, rate);
    CHECK(p.resampled);
    CHECK(!p.cut);
    CHECK(std::fabs(p.seconds - 2.0) < 0.01);
    CHECK(p.wav.compare(0, 4, "RIFF") == 0 && p.wav.compare(8, 8, "WAVEfmt ") == 0);
    CHECK(U16(p.wav, 20) == 1);      // PCM
    CHECK(U16(p.wav, 22) == 1);      // mono
    CHECK(U32(p.wav, 24) == 48000);
    CHECK(U16(p.wav, 34) == 16);
    CHECK(U32(p.wav, 40) == p.wav.size() - 44);
    CHECK(std::fabs((p.wav.size() - 44) / 2.0 - 96000.0) < 2.0);
    int peak = 0;
    for (size_t at = 44; at + 1 < p.wav.size(); at += 2) peak = std::max(peak, std::abs(int(int16_t(U16(p.wav, at)))));
    CHECK(std::abs(peak - 29195) < 200); // 0.891 of full scale
    CHECK(std::fabs(p.gainDb - 19.0) < 0.1);

    // longer than 30 s: cut; already at 48 kHz: not resampled
    std::vector<float> longer(size_t(48000) * 31, 0.5f);
    const auto c = listen::PrepareAudio(longer, longer, 48000);
    CHECK(c.cut && !c.resampled);
    CHECK(std::fabs(c.seconds - 30.0) < 1e-6);

    // silence is refused
    bool threw = false;
    try
    {
        listen::PrepareAudio(std::vector<float>(48000, 0.0f), {}, 48000);
    }
    catch (const std::exception& e)
    {
        threw = std::strstr(e.what(), "silent") != nullptr;
    }
    CHECK(threw);
}

void TestUrl()
{
    listen::Request rq;
    rq.similar = 99;
    rq.filters = {{"kind", "preset"}, {"plugin", "surge-xt"}, {"pack", ""}};
    const std::string url = listen::Url("http://127.0.0.1:8787/", rq);
    CHECK(url == "http://127.0.0.1:8787/v1/audio/analyze?similar=50&kind=preset&plugin=surge-xt");
    rq.similar = 0;
    rq.filters.clear();
    rq.embedding = true;
    CHECK(listen::Url("https://api.sample.cloud", rq) == "https://api.sample.cloud/v1/audio/analyze?similar=0&include=embedding");
    rq.embedding = false;
    rq.similar = 10;
    rq.compare = "note";
    CHECK(listen::Url("https://api.sample.cloud", rq) == "https://api.sample.cloud/v1/audio/analyze?similar=10&compare=note");
}

void TestRenderArgs()
{
    // nothing said: one long note, as the catalog renders every preset besides its preview (root C3 is render's default)
    const json d = listen::RenderArgs(json::object());
    CHECK(d["phrase"] == "note" && !d.contains("notes") && !d.contains("root"));
    CHECK(d["images"] == json::array() && d["label"] == "listen");
    // a phrase and root pass through
    const json p = listen::RenderArgs({{"phrase", "chord"}, {"root", "C2"}, {"similar", 3}});
    CHECK(p["phrase"] == "chord" && p["root"] == "C2" && !p.contains("similar"));
    // own notes: no phrase added
    const json n = listen::RenderArgs({{"notes", json::array({"C3"})}, {"tail_max_s", 2}});
    CHECK(!n.contains("phrase") && n["notes"].size() == 1 && n["tail_max_s"] == 2);
}

void TestCompare()
{
    CHECK(listen::Compare(json::object()) == "note");
    CHECK(listen::Compare({{"phrase", "chord"}}) == "preview");
    CHECK(listen::Compare({{"phrase", "note"}}) == "preview"); // a phrase given: as the peer asked, preview unless compare says
    CHECK(listen::Compare({{"notes", json::array({"C3"})}}) == "preview");
    CHECK(listen::Compare({{"render_id", "r1"}}) == "preview");
    CHECK(listen::Compare({{"render_id", "r1"}, {"compare", "note"}}) == "note");
    CHECK(listen::Compare({{"compare", "preview"}}) == "preview");
    bool threw = false;
    try
    {
        listen::Compare({{"compare", "timbre"}});
    }
    catch (const std::exception&)
    {
        threw = true;
    }
    CHECK(threw);
}

void TestAnalyze()
{
    int sleptMs = 0, tokens = 0;
    bool refreshed = false;
    auto token = [&](bool refresh) {
        ++tokens;
        refreshed |= refresh;
        return std::string(refresh ? "fresh" : "old");
    };
    auto sleep = [&](int ms) { sleptMs += ms; };

    // 401, then 503 with Retry-After, then the answer
    FakeTransport t;
    t.replies.push_back(Reply(401, R"({"type":"https://sample.cloud/errors#unauthorized","detail":"expired"})"));
    t.replies.push_back(Reply(503, "{}", {{"retry-after", "3"}}));
    t.replies.push_back(Reply(200, R"({"model":"clap","seconds":2,"neighbours":20,"tags":{},"similar":{"data":[]}})"));
    const json a = listen::Analyze(t, "http://x/v1/audio/analyze?similar=10", "RIFFdata", token, sleep);
    CHECK(a.value("model", "") == "clap");
    CHECK(t.requests.size() == 3);
    CHECK(t.requests[0].method == "POST" && t.requests[0].body == "RIFFdata");
    CHECK(Header(t.requests[0], "Authorization") == "Bearer old");
    CHECK(Header(t.requests[1], "Authorization") == "Bearer fresh");
    CHECK(refreshed && sleptMs == 3000);

    // a second 503 gives up, with the wait in the message
    FakeTransport busy;
    busy.replies.push_back(Reply(503, "{}", {{"retry-after", "2"}}));
    busy.replies.push_back(Reply(503, "{}", {{"retry-after", "4"}}));
    std::string message;
    try
    {
        listen::Analyze(busy, "u", "w", token, sleep);
    }
    catch (const std::exception& e)
    {
        message = e.what();
    }
    CHECK(message.find("busy") != std::string::npos && message.find("4 s") != std::string::npos);

    // the other errors say what to do
    auto errorFor = [&](int status, const std::string& body) {
        FakeTransport f;
        f.replies.push_back(Reply(status, body));
        if (status == 401) f.replies.push_back(Reply(status, body));
        try
        {
            listen::Analyze(f, "u", "w", token, sleep);
        }
        catch (const std::exception& e)
        {
            return std::string(e.what());
        }
        return std::string("no error");
    };
    CHECK(errorFor(401, "{}").find("sign in again") != std::string::npos);
    CHECK(errorFor(403, R"({"title":"insufficient_scope"})").find("catalog:read") != std::string::npos);
    CHECK(errorFor(404, "").find("no /v1/audio/analyze") != std::string::npos);
    CHECK(errorFor(422, R"({"detail":"not audio"})").find("not audio") != std::string::npos);
    CHECK(errorFor(429, "{}").find("30 a minute") != std::string::npos);
    CHECK(errorFor(500, R"({"type":"x#internal","detail":"boom"})").find("HTTP 500 internal (boom)") != std::string::npos);

    // signed out: the token function's words come through
    FakeTransport none;
    std::string signedOut;
    try
    {
        listen::Analyze(none, "u", "w", [](bool) -> std::string { throw std::runtime_error("not signed in"); }, sleep);
    }
    catch (const std::exception& e)
    {
        signedOut = e.what();
    }
    CHECK(signedOut == "not signed in" && none.requests.empty());
}

void TestSummarize()
{
    const json answer = json::parse(R"({
        "model": "laion/larger_clap_general", "seconds": 2.5, "elapsed_ms": 480, "neighbours": 20,
        "tags": {
            "instruments": [{"term": "keys", "votes": 12, "of": 18, "share": 0.67}, {"term": "keys/bell", "votes": 6, "of": 18, "share": 0.333}],
            "genres": [], "moods": [{"term": "calm", "votes": 4, "of": 10, "share": 0.4}]
        },
        "similar": {"object": "list", "data": [
            {"id": "a1", "kind": "preset", "title": "Bell Pad", "similarity": 0.8712,
             "preset": {"plugin": {"slug": "surge-xt", "name": "Surge XT"}, "category": "Pads"}, "pack": null},
            {"id": "b2", "kind": "sample", "title": "Glass Bell C4", "similarity": 0.8011, "pack": {"title": "Bells"}}
        ]}
    })");
    const json s = listen::Summarize(answer);
    CHECK(s["heard_seconds"] == 2.5);
    CHECK(s["tags"]["instruments"][0] == "keys 67% (12 of 18)");
    CHECK(s["tags"]["instruments"][1] == "keys/bell 33% (6 of 18)");
    CHECK(!s["tags"].contains("genres"));
    CHECK(s["tags"]["moods"][0] == "calm 40% (4 of 10)");
    CHECK(s["similar"].size() == 2);
    CHECK(s["similar"][0]["synth"] == "Surge XT" && s["similar"][0]["synth_slug"] == "surge-xt" && s["similar"][0]["category"] == "Pads");
    CHECK(s["similar"][0]["similarity"] == 0.87);
    CHECK(s["similar"][0]["page"] == "https://sample.cloud/sounds/a1");
    CHECK(s["similar"][1]["pack"] == "Bells" && !s["similar"][1].contains("synth"));
    CHECK(s["note"].get<std::string>().find("not a verdict") != std::string::npos);
    CHECK(!s.contains("compare"));

    // compare=note echoed: said in the summary and its note
    json noteAnswer = answer;
    noteAnswer["compare"] = "note";
    const json n = listen::Summarize(noteAnswer);
    CHECK(n["compare"] == "note");
    CHECK(n["note"].get<std::string>().find("long-note render") != std::string::npos);
}
} // namespace

int main()
{
    TestPrepare();
    TestUrl();
    TestRenderArgs();
    TestCompare();
    TestAnalyze();
    TestSummarize();
    if (g_failures) std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    else std::printf("listen: all checks passed\n");
    return g_failures ? 1 : 0;
}
