#include "listen.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace scc::listen
{
using nlohmann::json;

namespace
{
std::string Str(const json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string Pcm16MonoWav(const std::vector<float>& x, int rate)
{
    const uint32_t data = uint32_t(x.size() * 2);
    std::string out;
    out.reserve(44 + data);
    auto put = [&](uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(char(uint8_t(v >> (8 * i))));
    };
    out += "RIFF";
    put(36 + data, 4);
    out += "WAVEfmt ";
    put(16, 4);
    put(1, 2); // PCM
    put(1, 2); // mono
    put(uint32_t(rate), 4);
    put(uint32_t(rate * 2), 4);
    put(2, 2);
    put(16, 2);
    out += "data";
    put(data, 4);
    for (float v : x) put(uint32_t(uint16_t(int16_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)))), 2);
    return out;
}

/// "problem+json" words of an error answer (as samplecloud-cpp reads them): code and message.
std::pair<std::string, std::string> Problem(const std::string& body)
{
    const json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return {};
    std::string code = Str(j, "type");
    if (const size_t hash = code.find('#'); hash != std::string::npos) code = code.substr(hash + 1);
    if (code.empty()) code = Str(j, "error");
    std::string message = Str(j, "detail");
    if (message.empty()) message = Str(j, "title");
    if (message.empty()) message = Str(j, "error_description");
    return {code, message};
}

int RetryAfterMs(const samplecloud::HttpResponse& r, int fallbackS)
{
    const std::string h = r.Header("retry-after");
    const int s = h.empty() ? fallbackS : std::atoi(h.c_str());
    return std::clamp(s, 1, 10) * 1000;
}

std::string Percent(double share) { return std::to_string(int(std::lround(share * 100))) + "%"; }
} // namespace

Prepared PrepareAudio(const std::vector<float>& l, const std::vector<float>& r, int rate)
{
    if (rate <= 0 || l.empty()) throw std::runtime_error("the render has no audio");
    const size_t n = std::min(l.size(), r.empty() ? l.size() : r.size());
    Prepared p;
    // the mono mix at the render's rate, then at 48 kHz
    const double ratio = double(rate) / kRate;
    p.resampled = rate != kRate;
    size_t outFrames = p.resampled ? size_t(double(n) / ratio) : n;
    const size_t maxFrames = size_t(kMaxSeconds * kRate);
    if (outFrames > maxFrames)
    {
        outFrames = maxFrames;
        p.cut = true;
    }
    auto mono = [&](size_t i) { return r.empty() ? l[i] : 0.5f * (l[i] + r[i]); };
    std::vector<float> x(outFrames);
    for (size_t i = 0; i < outFrames; ++i)
    {
        if (!p.resampled)
        {
            x[i] = mono(i);
            continue;
        }
        const double at = double(i) * ratio;
        const size_t a = std::min(size_t(at), n - 1), b = std::min(a + 1, n - 1);
        const float t = float(at - double(a));
        x[i] = mono(a) + (mono(b) - mono(a)) * t;
    }
    float peak = 0;
    for (float v : x)
        if (std::isfinite(v)) peak = std::max(peak, std::fabs(v));
    if (peak < 1e-5f) throw std::runtime_error("the render is silent: there is nothing to listen to (check the notes and the synth's volume)");
    // CLAP hears the sound, not its level: bring the peak to -1 dBFS so 16 bits keep it all
    const float gain = 0.891f / peak;
    for (float& v : x) v = std::isfinite(v) ? v * gain : 0.0f;
    p.gainDb = 20.0 * std::log10(double(gain));
    p.seconds = double(outFrames) / kRate;
    p.wav = Pcm16MonoWav(x, kRate);
    return p;
}

std::string Url(const std::string& apiBase, const Request& request)
{
    std::vector<std::pair<std::string, std::string>> q;
    q.emplace_back("similar", std::to_string(std::clamp(request.similar, 0, kMaxSimilar)));
    if (!request.compare.empty()) q.emplace_back("compare", request.compare);
    if (request.embedding) q.emplace_back("include", "embedding");
    for (const auto& f : request.filters)
        if (!f.second.empty()) q.push_back(f);
    std::string base = apiBase;
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base + "/v1/audio/analyze?" + samplecloud::FormEncode(q);
}

json Analyze(samplecloud::HttpTransport& transport, const std::string& url, const std::string& wav, const TokenFn& token,
             const SleepFn& sleep)
{
    bool refreshed = false, waited = false;
    for (;;)
    {
        samplecloud::HttpRequest rq;
        rq.method = "POST";
        rq.url = url;
        rq.timeoutSeconds = 60;
        rq.headers = {{"Authorization", "Bearer " + token(refreshed)}, {"Content-Type", "audio/wav"}, {"Accept", "application/json"}};
        rq.body = wav;
        auto res = transport.Send(rq);
        if (!res) throw std::runtime_error("cannot reach sample.cloud: " + res.error().message);
        const auto& r = *res;
        if (r.IsSuccess())
        {
            json j = json::parse(r.body, nullptr, false);
            if (j.is_discarded() || !j.is_object()) throw std::runtime_error("sample.cloud gave an answer that is not JSON");
            return j;
        }
        const auto [code, message] = Problem(r.body);
        const std::string said = message.empty() ? "" : " (" + message + ")";
        switch (r.status)
        {
        case 401:
            if (!refreshed)
            {
                refreshed = true;
                continue;
            }
            throw std::runtime_error("sample.cloud did not accept the sign-in: ask the user to sign in again in Chameleon (Settings > Account)" + said);
        case 403:
            throw std::runtime_error("sample.cloud refused the analysis" + said +
                                     ": the sign-in needs the catalog:read scope; ask the user to sign in again in Chameleon (Settings > Account)");
        case 404:
            throw std::runtime_error("this sample.cloud server has no /v1/audio/analyze yet (it is new); try again after it is updated");
        case 413: throw std::runtime_error("the sound is too big for sample.cloud (over 20 MB)" + said);
        case 422: throw std::runtime_error("sample.cloud could not hear the sound as audio" + said);
        case 429:
            throw std::runtime_error("too many analyses: sample.cloud takes about 30 a minute; wait " +
                                     std::to_string(RetryAfterMs(r, 10) / 1000) + " s and try again");
        case 503:
            if (!waited)
            {
                waited = true;
                sleep(RetryAfterMs(r, 2));
                continue;
            }
            throw std::runtime_error("sample.cloud is busy analyzing other sounds; try again in " + std::to_string(RetryAfterMs(r, 5) / 1000) + " s");
        default:
            throw std::runtime_error("sample.cloud answered HTTP " + std::to_string(r.status) + (code.empty() ? "" : " " + code) + said);
        }
    }
}

json Summarize(const json& answer, size_t maxTerms)
{
    json out = json::object();
    if (answer.contains("seconds")) out["heard_seconds"] = answer["seconds"];
    if (const std::string m = Str(answer, "model"); !m.empty()) out["model"] = m;
    if (answer.contains("neighbours")) out["neighbours"] = answer["neighbours"];
    const std::string compare = Str(answer, "compare");
    if (!compare.empty()) out["compare"] = compare;

    json tags = json::object();
    if (const auto t = answer.find("tags"); t != answer.end() && t->is_object())
        for (const char* facet : {"instruments", "genres", "moods", "attributes"})
        {
            const auto list = t->find(facet);
            if (list == t->end() || !list->is_array() || list->empty()) continue;
            json terms = json::array();
            for (const auto& x : *list)
            {
                if (terms.size() >= maxTerms) break;
                const std::string term = Str(x, "term");
                if (term.empty()) continue;
                const double share = x.value("share", 0.0);
                terms.push_back(term + " " + Percent(share) + " (" + std::to_string(x.value("votes", 0)) + " of " + std::to_string(x.value("of", 0)) + ")");
            }
            if (!terms.empty()) tags[facet] = terms;
        }
    out["tags"] = tags;

    json similar = json::array();
    const json* data = nullptr;
    if (const auto s = answer.find("similar"); s != answer.end())
    {
        if (s->is_object() && s->contains("data") && (*s)["data"].is_array()) data = &(*s)["data"];
        else if (s->is_array()) data = &*s;
    }
    if (data)
        for (const auto& a : *data)
        {
            json item = {{"title", Str(a, "title")}, {"kind", Str(a, "kind")}};
            if (const auto sim = a.find("similarity"); sim != a.end() && sim->is_number())
                item["similarity"] = std::round(sim->get<double>() * 100.0) / 100.0;
            if (const auto pr = a.find("preset"); pr != a.end() && pr->is_object())
            {
                if (const auto pl = pr->find("plugin"); pl != pr->end() && pl->is_object())
                {
                    item["synth"] = Str(*pl, "name");
                    item["synth_slug"] = Str(*pl, "slug");
                }
                if (const std::string c = Str(*pr, "category"); !c.empty()) item["category"] = c;
            }
            else if (const auto pk = a.find("pack"); pk != a.end() && pk->is_object())
                item["pack"] = Str(*pk, "title");
            const std::string id = Str(a, "id");
            item["id"] = id;
            if (!id.empty()) item["page"] = "https://sample.cloud/sounds/" + id;
            similar.push_back(std::move(item));
        }
    out["similar"] = similar;
    out["note"] = "The tags are hints voted by the nearest catalog sounds (votes of the neighbours that have a term of that facet), "
                  "not a verdict. similarity is the cosine between CLAP embeddings (1 = the same sound): compare the values with each other "
                  "rather than reading them as absolute.";
    if (compare == "note")
        out["note"] = out["note"].get<std::string>() +
                      " similar holds catalog presets compared by their long-note render (the timbre alone); the tags still come "
                      "from the previews.";
    return out;
}

json RenderArgs(const json& args)
{
    json out = json::object();
    for (const char* key : {"notes", "phrase", "root", "tail_max_s", "snapshot", "preset"})
        if (args.contains(key)) out[key] = args[key];
    if (!out.contains("notes") && !out.contains("phrase")) out["phrase"] = kDefaultPhrase;
    out["images"] = json::array();
    out["label"] = "listen";
    return out;
}

std::string Compare(const json& args)
{
    if (const auto it = args.find("compare"); it != args.end() && !it->is_null())
    {
        const std::string c = it->is_string() ? it->get<std::string>() : std::string();
        if (c != "note" && c != "preview") throw std::runtime_error("\"compare\" is note or preview");
        return c;
    }
    if (args.contains("render_id") || args.contains("notes") || args.contains("phrase")) return "preview";
    return "note";
}

} // namespace scc::listen
