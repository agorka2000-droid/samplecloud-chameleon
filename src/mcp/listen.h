#pragma once
// "Listening" to a render through sample.cloud: POST /v1/audio/analyze takes a sound, CLAP hears
// its first 30 seconds and the API answers with the terms of the nearest catalog sounds (tags) and
// the most similar sounds and presets (SampleCloud docs/embeddings.md). The MCP tool `listen`
// (mcp_hub.cpp) uses this; nothing here touches the hub, so tools/listen_test.cpp checks it with a
// fake transport and no network.

#include <samplecloud/http.h>

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace scc::listen
{

constexpr int kRate = 48000;           ///< what is sent: CLAP's own rate
constexpr double kMaxSeconds = 30.0;   ///< CLAP hears no more
constexpr int kMaxSimilar = 50;

/// The audio to send: a 16-bit PCM mono WAV at 48 kHz.
struct Prepared
{
    std::string wav;
    double seconds = 0;   ///< of audio in it
    double gainDb = 0;    ///< applied to bring the peak to -1 dBFS
    bool resampled = false;
    bool cut = false;     ///< the render was longer than kMaxSeconds
};

/// The two channels mixed to mono, resampled to 48 kHz (linear) when rate differs, the first 30 s,
/// the peak brought to -1 dBFS. Throws when there is no sound (empty or silent).
Prepared PrepareAudio(const std::vector<float>& l, const std::vector<float>& r, int rate);

/// What to ask besides the sound.
struct Request
{
    int similar = 10;                                          ///< 0..50
    std::vector<std::pair<std::string, std::string>> filters;  ///< GET /v1/assets filters: kind, plugin, instrument, pack
    bool embedding = false;                                    ///< include=embedding
    std::string compare;                                       ///< "note" or "preview"; empty: the server's default (preview)
};

/// apiBase ("https://api.sample.cloud", as Client::ApiBase gives it) + the endpoint and its query.
std::string Url(const std::string& apiBase, const Request& request);

/// The access token; forceRefresh after a 401. Throws (with words for the assistant) when the
/// user is not signed in.
using TokenFn = std::function<std::string(bool forceRefresh)>;
using SleepFn = std::function<void(int ms)>;

/// Sends the WAV and returns the API's answer. A 401 is retried once with a refreshed token and a
/// 503 once after its Retry-After (at most 10 s). Other failures throw std::runtime_error with a
/// message the assistant can act on.
nlohmann::json Analyze(samplecloud::HttpTransport& transport, const std::string& url, const std::string& wav, const TokenFn& token,
                       const SleepFn& sleep);

/// The answer in a compact form for a language model: tags as "term 60% (6 of 10)" per facet,
/// similar sounds and presets with title, kind, synth or pack, similarity and page, and a note
/// that the tags are hints.
nlohmann::json Summarize(const nlohmann::json& answer, size_t maxTerms = 6);

/// listen's own render without notes or phrase: one long note, as the catalog renders every preset
/// besides its preview, so the timbre is compared with theirs on equal terms (compare=note).
inline constexpr const char* kDefaultPhrase = "note";

/// render's arguments for listen's own render: the tool's notes / phrase / root / tail_max_s / snapshot /
/// preset, and without notes or phrase kDefaultPhrase (at render's default root, C3).
nlohmann::json RenderArgs(const nlohmann::json& args);

/// What to compare the sound with (analyze's compare): the tool's "compare" when given ("note" or
/// "preview", else throws); "note" for listen's own render without notes or phrase; "preview" for
/// notes, a phrase or a render_id. "note" searches the catalog presets' long-note renders,
/// "preview" every sound's preview.
std::string Compare(const nlohmann::json& args);

} // namespace scc::listen
