#include "cloud_session.h"

#include "plugin_info.h"
#include "settings.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <random>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace scc
{

namespace sc = samplecloud;

// --- LatestJobThread -----------------------------------------------------------------------------

void LatestJobThread::Post(std::function<void()> job)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_quit) return;
    m_pending = std::move(job);
    if (!m_thread.joinable()) m_thread = std::thread([this] { Run(); });
    m_cv.notify_one();
}

void LatestJobThread::Stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_quit = true;
        m_pending = nullptr;
        m_cv.notify_one();
    }
    if (m_thread.joinable()) m_thread.join();
}

void LatestJobThread::Run()
{
    for (;;)
    {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this] { return m_quit || m_pending; });
            if (m_quit) return;
            job = std::move(m_pending);
            m_pending = nullptr;
        }
        job();
    }
}

// --- helpers -------------------------------------------------------------------------------------

namespace
{
std::shared_ptr<sc::Client> SharedClient()
{
    static std::mutex mutex;
    static std::weak_ptr<sc::Client> weak;
    std::lock_guard<std::mutex> lock(mutex);
    if (auto c = weak.lock()) return c;
    sc::ClientConfig cfg;
    if (const char* api = std::getenv("SAMPLECLOUD_API"); api && *api) cfg.apiBase = api; // development servers
    cfg.clientId = SCC_OAUTH_CLIENT_ID;
    cfg.userAgent = "SampleCloudChameleon/" SCC_VERSION;
    // the credential store of SampleCloud Player: one sign-in for both plugins
    cfg.tokenStore = sc::MakeDefaultTokenStore(SCC_TOKEN_STORE_NAME);
    auto c = std::make_shared<sc::Client>(cfg);
    weak = c;
    return c;
}

std::string Friendly(const sc::Error& e)
{
    switch (e.kind)
    {
    case sc::Error::Kind::Network: return "Cannot reach sample.cloud (" + e.message + ")";
    case sc::Error::Kind::NotSignedIn: return "Sign in to sample.cloud first";
    case sc::Error::Kind::Cancelled: return "Cancelled";
    default: break;
    }
    if (e.Is("not_available")) return "This is not available for download";
    if (e.Is("revoked")) return "Access to this was revoked";
    if (e.Is("library_locked")) return "The library folder is busy (another download is running)";
    if (e.status >= 500) return "sample.cloud is not answering right now (HTTP " + std::to_string(e.status) + ")";
    if (e.status == 429) return "Too many requests to sample.cloud, wait a little";
    return e.message.empty() ? e.ToString() : e.message;
}

/// An error that may pass if the same request is made again a bit later: no answer, a server
/// error (the API restarting during a deploy answers 502), too many requests, a broken download.
bool Retryable(const sc::Error& e)
{
    switch (e.kind)
    {
    case sc::Error::Kind::Network:
    case sc::Error::Kind::Parse: // a proxy's HTML error page instead of JSON
    case sc::Error::Kind::Checksum: return true;
    // a token refresh that met a server error is an OAuth error with the same status
    case sc::Error::Kind::Api:
    case sc::Error::Kind::OAuth: return e.status == 0 || e.status == 408 || e.status == 429 || e.status >= 500;
    default: return false;
    }
}

/// The default scopes of samplecloud-cpp and the one preset uploads need.
const char* const kScopesWithUploads = "profile:read catalog:read library:read library:write downloads presets:write";

std::string RandomKey()
{
    static const char* hex = "0123456789abcdef";
    std::random_device rd;
    std::string s;
    for (int i = 0; i < 32; ++i) s += hex[rd() & 15];
    return s;
}

std::string JsonString(const nlohmann::json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::vector<std::string> JsonStrings(const nlohmann::json& j, const char* key)
{
    std::vector<std::string> out;
    const auto it = j.find(key);
    if (it == j.end()) return out;
    if (it->is_string()) out.push_back(it->get<std::string>());
    else if (it->is_array())
        for (const auto& x : *it)
            if (x.is_string()) out.push_back(x.get<std::string>());
    return out;
}

std::filesystem::path ProductsCachePath() { return std::filesystem::u8path(CloudSession::DataFolder()) / "plugin-products.json"; }

/// The synths Chameleon was tried with, for servers that do not list plugin products yet.
std::vector<PluginProduct> BuiltInProducts()
{
    PluginProduct surge;
    surge.slug = "surge-xt";
    surge.name = "Surge XT";
    surge.vendor = "Surge Synth Team";
    surge.website = "https://surge-synthesizer.github.io";
    surge.presetFormats = {"fxp"};
    surge.clapIds = {"org.surge-synth-team.surge-xt"};
    surge.vst3ClassIds = {"ABCDEF019182FAEB566D624153675854"};
    PluginProduct odin;
    odin.slug = "odin-2";
    odin.name = "Odin 2";
    odin.vendor = "TheWaveWarden";
    odin.website = "https://thewavewarden.com/odin2";
    odin.presetFormats = {"odin"};
    odin.clapIds = {"com.thewavewarden.odin2"};
    odin.vst3ClassIds = {"ABCDEF019182FAEB574157414F44494E"};
    return {surge, odin};
}

void ForgetPatterns(CloudSession::View& v)
{
    v.patterns = std::make_shared<std::vector<std::shared_ptr<const Pattern>>>();
    v.patternsLoaded = v.patternsMore = false;
    v.patternsTotal = -1;
    v.patternsError.clear();
}

void ForgetMarks(CloudSession::View& v)
{
    if (v.patternFilters.mine) ForgetPatterns(v);
    v.ownGenres = nullptr;
    v.marksLoaded = false;
    v.hearted.clear();
    v.mineLoaded = false;
    v.mine.clear();
    v.deleteError.clear();
    v.votes.clear();
    if (!v.ownTags.empty()) ++v.catalogVersion; // the search knew them
    v.ownTags.clear();
    v.recentTags.clear();
    v.ownTagsKnown = false;
    v.marksError.clear();
}

/// Why a like, dislike or heart was not saved, as the editor says it.
std::string MarkError(const sc::Error& e)
{
    // 403: the account cannot vote (email not confirmed) or not on this preset; the server says which
    if (e.kind == sc::Error::Kind::Api && e.status == 403 && !e.message.empty()) return "Not saved: " + e.message;
    if (e.kind == sc::Error::Kind::Api && e.status == 429) return "Not saved: too many likes at once. Wait a minute.";
    if (e.kind == sc::Error::Kind::Api && e.status == 409) return "Not saved: " + (e.message.empty() ? std::string("your favorites are full") : e.message);
    return "Not saved: " + Friendly(e);
}

/// Why a tag was not saved.
std::string TagError(const sc::Error& e)
{
    if (e.kind == sc::Error::Kind::Api && (e.status == 409 || e.status == 422 || e.status == 429) && !e.message.empty()) return "Tag not saved: " + e.message;
    return "Tag not saved: " + Friendly(e);
}

std::string LowerAscii(std::string s)
{
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/// What a preset's object says about it: its synth's slug and its category.
std::pair<std::string, std::string> PresetSlugAndCategory(const sc::Asset& a)
{
    const auto p = a.raw.find("preset");
    if (p == a.raw.end() || !p->is_object()) return {};
    std::string slug;
    if (const auto pl = p->find("plugin"); pl != p->end() && pl->is_object()) slug = JsonString(*pl, "slug");
    return {slug, JsonString(*p, "category")};
}

std::string Trimmed(std::string s)
{
    const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && blank(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && blank(s[i])) ++i;
    return s.substr(i);
}
} // namespace

/// A development server on this computer may list files of its own.
static bool LocalServer()
{
    const char* api = std::getenv("SAMPLECLOUD_API");
    return api && std::string(api).rfind("http://127.0.0.1:", 0) == 0;
}

std::vector<PluginProduct> ParsePluginProducts(const nlohmann::json& j)
{
    std::vector<PluginProduct> out;
    const nlohmann::json* list = &j;
    if (j.is_object() && j.contains("data")) list = &j["data"];
    if (!list->is_array()) return out;
    for (const auto& x : *list)
    {
        if (!x.is_object()) continue;
        PluginProduct p;
        p.id = JsonString(x, "id");
        p.slug = JsonString(x, "slug");
        p.name = JsonString(x, "name");
        p.vendor = JsonString(x, "vendor");
        p.website = JsonString(x, "website");
        p.tagline = JsonString(x, "tagline");
        if (const auto i = x.find("installs"); i != x.end()) p.install = ParseSynthBuild(*i, ThisOs(), LocalServer());
        p.presetFormats = JsonStrings(x, "preset_formats");
        if (const auto ids = x.find("plugin_ids"); ids != x.end() && ids->is_object())
        {
            p.clapIds = JsonStrings(*ids, "clap_ids");
            for (auto& s : JsonStrings(*ids, "clap_id")) p.clapIds.push_back(s);
            p.vst3ClassIds = JsonStrings(*ids, "vst3_class_ids");
            for (auto& s : JsonStrings(*ids, "vst3_class_id")) p.vst3ClassIds.push_back(s);
            p.vst2Ids = JsonStrings(*ids, "vst2_ids");
        }
        if (const auto c = x.find("preset_count"); c != x.end() && c->is_number_integer()) p.presetCount = c->get<int64_t>();
        if (!p.slug.empty()) out.push_back(std::move(p));
    }
    return out;
}

// --- CloudSession --------------------------------------------------------------------------------

CloudSession::CloudSession(std::function<void()> requestMainThread)
    : m_client(SharedClient()), m_requestMainThread(std::move(requestMainThread))
{
    m_accountJobs.Post([this] { CheckAccount(); });
}

CloudSession::~CloudSession()
{
    m_quitting = true;
    m_cancelSignIn = true;
    m_cancelInstall = true;
    m_installJobs.Stop();
    m_uploadJobs.Stop();
    m_accountJobs.Stop();
    m_productJobs.Stop();
    m_searchJobs.Stop();
    m_markJobs.Stop();
    m_deleteJobs.Stop();
    m_tagJobs.Stop();
    m_patternJobs.Stop();
    m_genreJobs.Stop();
}

std::string CloudSession::AssetPageUrl(const std::string& assetId) { return "https://sample.cloud/sounds/" + assetId; }

std::string CloudSession::DataFolder()
{
    return (sc::LocalLibrary::DefaultRoot().parent_path() / "chameleon").u8string();
}

void CloudSession::Update(const std::function<void(View&)>& f)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    f(m_view);
}

void CloudSession::HandleSignedOutError(const sc::Error& e)
{
    if (e.kind != sc::Error::Kind::NotSignedIn) return;
    Update([](View& v) {
        v.account = Account::SignedOut;
        v.userName.clear();
        ForgetMarks(v);
    });
}

void CloudSession::CheckAccount()
{
    if (!m_client->IsSignedIn())
    {
        Update([](View& v) { v.account = Account::SignedOut; });
        return;
    }
    auto me = m_client->Me();
    if (me) RequestMarks();
    Update([&](View& v) {
        if (me)
        {
            v.account = Account::SignedIn;
            v.userName = me->name.empty() ? me->handle : me->name;
            v.accountMessage.clear();
        }
        else if (me.error().kind == sc::Error::Kind::NotSignedIn)
            v.account = Account::SignedOut;
        else
        {
            v.account = Account::SignedIn; // a session is stored; the server is just not reachable now
            v.accountMessage = Friendly(me.error());
        }
    });
}

void CloudSession::SignIn()
{
    m_cancelSignIn = false;
    Update([](View& v) {
        v.account = Account::SigningIn;
        v.userCode.clear();
        v.verificationUrl.clear();
        v.accountMessage.clear();
    });
    m_accountJobs.Post([this] {
        // the right to upload presets too; a server that does not offer it yet refuses the scope
        auto da = m_client->StartDeviceAuthorization(kScopesWithUploads);
        if (!da && da.error().Is("invalid_scope")) da = m_client->StartDeviceAuthorization();
        if (!da)
        {
            Update([&](View& v) {
                v.account = Account::SignedOut;
                v.accountMessage = Friendly(da.error());
            });
            return;
        }
        Update([&](View& v) {
            v.userCode = da->userCode;
            v.verificationUrl = da->verificationUriComplete;
        });
        auto r = m_client->WaitForDeviceAuthorization(*da, &m_cancelSignIn);
        if (!r)
        {
            Update([&](View& v) {
                v.account = Account::SignedOut;
                v.userCode.clear();
                v.verificationUrl.clear();
                if (r.error().kind != sc::Error::Kind::Cancelled)
                    v.accountMessage = r.error().Is("access_denied") ? "Sign-in was refused" :
                                       r.error().Is("expired_token") ? "The code expired. Try again." : Friendly(r.error());
            });
            return;
        }
        Update([](View& v) {
            v.userCode.clear();
            v.verificationUrl.clear();
        });
        CheckAccount();
        // the preset that asked for the sign-in
        bool again = false;
        Read([&](const View& v) { again = v.account == Account::SignedIn && v.installNeedsSignIn && !v.installing; });
        if (again) RetryInstall();
    });
}

void CloudSession::CancelSignIn() { m_cancelSignIn = true; }

void CloudSession::SignOut()
{
    m_cancelSignIn = true;
    m_accountJobs.Post([this] {
        (void)m_client->SignOut();
        Update([this](View& v) {
            v.account = Account::SignedOut;
            v.userName.clear();
            v.accountMessage.clear();
            v.uploadConfigLoaded = false; // the credit and the limits are the account's
            ForgetMarks(v);
            m_markChanges.clear();
            m_heartedAssets.clear();
        });
    });
}

void CloudSession::CountTags(View& v)
{
    v.tagCounts.clear();
    for (const auto& a : v.results)
    {
        for (const auto& t : a.tags) ++v.tagCounts[t];
        if (const auto own = v.ownTags.find(a.id); own != v.ownTags.end())
            for (const auto& t : own->second) ++v.tagCounts[t];
    }
    v.tagCountsPartial = v.hasMore;
}

void CloudSession::LoadProducts()
{
    Update([](View& v) {
        v.productsLoading = true;
        v.productsError.clear();
        v.productsRetryable = false;
    });
    m_productJobs.Post([this] {
        const auto cache = ProductsCachePath();
        {
            std::ifstream in(cache, std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
            auto cached = ParsePluginProducts(j);
            if (!cached.empty())
                Update([&](View& v) {
                    v.products = std::move(cached);
                    ++v.productsVersion;
                    v.productsLoaded = true;
                });
        }
        int status = 0;
        auto r = m_client->Call("GET", "/v1/plugin-products", {{"has_presets", "true"}}, nullptr, sc::Client::Auth::None, {}, &status);
        if (r)
        {
            auto fresh = ParsePluginProducts(*r);
            std::error_code ec;
            std::filesystem::create_directories(cache.parent_path(), ec);
            const auto tmp = std::filesystem::path(cache).concat(".tmp");
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out << r->dump();
            }
            std::filesystem::rename(tmp, cache, ec);
            Update([&](View& v) {
                v.products = std::move(fresh);
                ++v.productsVersion;
                v.productsLoaded = true;
                v.productsLoading = false;
            });
            return;
        }
        Update([&](View& v) {
            v.productsLoading = false;
            if (v.products.empty())
            {
                // a server without the list (or offline, first run): the synths we know
                v.products = BuiltInProducts();
                ++v.productsVersion;
                v.productsLoaded = true;
            }
            if (status != 404)
            {
                v.productsError = Friendly(r.error());
                v.productsRetryable = Retryable(r.error());
            }
            else
                m_legacyServer = true; // no plugin products: no list filter either
        });
    });
}

static std::map<std::string, int64_t> FacetOf(const sc::Page<sc::Asset>& page, const char* name)
{
    const auto it = page.facets.find(name);
    return it != page.facets.end() ? it->second : std::map<std::string, int64_t>{};
}

void CloudSession::Search(const SearchFilters& filters, bool more)
{
    std::string cursor;
    Update([&](View& v) {
        if (more) cursor = v.nextCursor;
        v.filters = filters;
        v.searching = true;
        v.searchError.clear();
        v.searchRetryable = false;
        v.searchErrorMore = false;
    });
    m_searchJobs.Post([this, filters, more, cursor] {
        if (filters.heartedOnly)
        {
            SearchHearted(filters);
            return;
        }
        if (filters.plugins.empty())
        {
            Update([&](View& v) {
                if (v.filters != filters) return;
                v.searching = false;
                v.searched = true;
                v.results.clear();
                v.total = 0;
                v.hasMore = false;
                v.pluginCounts.clear();
                v.categoryCounts.clear();
                v.tagCounts.clear();
            });
            return;
        }
        std::string plugins;
        for (const auto& p : filters.plugins) plugins += (plugins.empty() ? "" : ",") + p;
        sc::AssetQuery q;
        q.q = filters.q;
        q.kind = "preset";
        q.extra.push_back({"plugin", plugins});
        if (!filters.category.empty()) q.extra.push_back({"preset_category", filters.category});
        // the author and the tags narrow the counts too: they are filters of the whole list
        std::vector<std::pair<std::string, std::string>> narrow;
        if (!filters.author.empty()) narrow.push_back({"preset_author", filters.author});
        if (!filters.tags.empty())
        {
            std::string tags;
            for (const auto& t : filters.tags) tags += (tags.empty() ? "" : ",") + t;
            narrow.push_back({"tag", tags});
        }
        if (!filters.notTags.empty())
        {
            std::string tags;
            for (const auto& t : filters.notTags) tags += (tags.empty() ? "" : ",") + t;
            narrow.push_back({"exclude_tag", tags});
        }
        // the tags filter and are counted together with the user's own
        bool own = false;
        Read([&](const View& v) { own = !v.ownTags.empty(); });
        if (own) narrow.push_back({"my_tags", "true"});
        q.extra.insert(q.extra.end(), narrow.begin(), narrow.end());
        switch (filters.sort)
        {
        case PresetSort::Default: q.sort = filters.q.empty() ? "title" : ""; break;
        case PresetSort::Title: q.sort = "title"; break;
        case PresetSort::Synth: q.sort = "plugin"; break;
        case PresetSort::Category: q.sort = "preset_category"; break;
        case PresetSort::Author: q.sort = "preset_author"; break;
        }
        const bool descending = filters.sort != PresetSort::Default && filters.descending;
        if (descending) q.extra.push_back({"order", "desc"});
        q.limit = 60;
        q.cursor = cursor;
        q.includeFacets = !more; // the tags are of the presets found, the category included
        if (m_legacyServer && filters.plugins.size() > 1 && !more)
        {
            // A server from before the list filter (plugin=a,b): one search per synth, merged.
            std::vector<sc::Asset> items;
            int64_t total = 0;
            std::map<std::string, int64_t> pluginCounts, categoryCounts;
            std::string error;
            bool retryable = false;
            for (const auto& p : filters.plugins)
            {
                sc::AssetQuery one = q;
                one.extra = {{"plugin", p}};
                if (!filters.category.empty()) one.extra.push_back({"preset_category", filters.category});
                one.extra.insert(one.extra.end(), narrow.begin(), narrow.end());
                one.sort = filters.q.empty() ? "title" : ""; // the only orders such a server knows
                one.includeFacets = true;
                auto r = m_client->SearchAssets(one);
                if (!r)
                {
                    error = Friendly(r.error());
                    retryable = Retryable(r.error());
                    break;
                }
                const int64_t n = r->total ? *r->total : int64_t(r->items.size());
                total += n;
                pluginCounts[p] = n;
                if (const auto f = r->facets.find("preset_category"); f != r->facets.end())
                    for (const auto& [name, count] : f->second) categoryCounts[name] += count;
                for (auto& a : r->items) items.push_back(std::move(a));
            }
            SortPresets(items, filters.sort, descending);
            Update([&](View& v) {
                if (v.filters != filters) return;
                v.searching = false;
                v.searched = true;
                if (!error.empty())
                {
                    v.searchError = error;
                    v.searchRetryable = retryable;
                    v.results.clear();
                    v.hasMore = false;
                    v.total = -1;
                    return;
                }
                v.results = std::move(items);
                v.hasMore = false;
                v.nextCursor.clear();
                v.total = total;
                v.pluginCounts = std::move(pluginCounts);
                v.pluginCountsKnown = true;
                if (filters.category.empty()) v.categoryCounts = std::move(categoryCounts);
                CountTags(v);
            });
            return;
        }
        auto page = m_client->SearchAssets(q);
        // The counts of a list leave out its own filter, so that they say what a click would find:
        // with a category or a synth picked, that list's counts take a request of their own, sent
        // once the presets are shown.
        const bool synthPicked = !filters.installed.empty() && filters.installed != filters.plugins;
        const bool ownCategories = filters.category.empty(), ownPlugins = !synthPicked;
        Update([&](View& v) {
            if (v.filters != filters) return;
            v.searching = false;
            v.searched = true;
            if (!page)
            {
                v.searchError = Friendly(page.error());
                v.searchRetryable = Retryable(page.error());
                v.searchErrorMore = more;
                if (!more)
                {
                    // not the last search's presets under this one's error
                    v.results.clear();
                    v.hasMore = false;
                    v.total = -1;
                }
                return;
            }
            if (!more) v.results.clear();
            for (auto& a : page->items) v.results.push_back(std::move(a));
            v.hasMore = page->hasMore && !page->nextCursor.empty();
            v.nextCursor = page->nextCursor;
            if (!more) v.total = page->total ? *page->total : -1;
            if (const auto tags = page->facets.find("tag"); tags != page->facets.end())
            {
                v.tagCounts = tags->second;
                v.tagCountsPartial = false;
            }
            else if (!more || v.tagCountsPartial)
                CountTags(v);
            if (more) return;
            if (ownPlugins)
            {
                v.pluginCounts = FacetOf(*page, "plugin");
                v.pluginCountsKnown = true;
            }
            if (ownCategories) v.categoryCounts = FacetOf(*page, "preset_category");
        });
        if (more || !page) return;
        auto countsOf = [&](const std::string& slugs, bool withCategory) -> std::optional<sc::Page<sc::Asset>> {
            bool current = false;
            Read([&](const View& v) { current = v.filters == filters; });
            if (!current) return std::nullopt; // a newer search waits
            sc::AssetQuery c = q;
            c.extra = {{"plugin", slugs}};
            if (withCategory && !filters.category.empty()) c.extra.push_back({"preset_category", filters.category});
            c.extra.insert(c.extra.end(), narrow.begin(), narrow.end());
            c.includeFacets = true;
            c.limit = 1;
            c.cursor.clear();
            auto r = m_client->SearchAssets(c);
            if (!r) return std::nullopt;
            return std::move(*r);
        };
        if (!ownPlugins && !m_legacyServer)
        {
            std::string all;
            for (const auto& p : filters.installed) all += (all.empty() ? "" : ",") + p;
            const auto counts = countsOf(all, true);
            Update([&](View& v) {
                if (v.filters != filters) return;
                // failed: not the counts of other filters
                v.pluginCounts = FacetOf(counts ? *counts : *page, "plugin");
                v.pluginCountsKnown = counts.has_value();
            });
        }
        if (!ownCategories)
            if (const auto counts = countsOf(plugins, false))
                Update([&](View& v) {
                    if (v.filters == filters) v.categoryCounts = FacetOf(*counts, "preset_category");
                });
    });
}

void CloudSession::GetPreset(const std::string& assetId, const std::string& title, const std::string& productSlug, bool acceptTerms)
{
    m_cancelInstall = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastGet = GetRequest{assetId, title, productSlug, acceptTerms};
    }
    Update([&](View& v) {
        v.installing = true;
        v.installFailed = false;
        v.installRetryable = false;
        v.installNeedsSignIn = false;
        v.installTitle = title;
        v.installMessage = "Getting " + title + "...";
        v.progress = {};
        v.termsNeeded = false;
    });
    m_installJobs.Post([this, assetId, title, productSlug, acceptTerms] { RunGet(assetId, title, productSlug, acceptTerms); });
}

void CloudSession::RunGet(std::string assetId, std::string title, std::string productSlug, bool acceptTerms)
{
    auto fail = [&](const std::string& msg, bool retryable) {
        Update([&](View& v) {
            v.installing = false;
            v.installFailed = true;
            v.installRetryable = retryable;
            v.installMessage = msg;
        });
    };
    // no account: the status bar offers to sign in, and the preset comes once that is done
    auto failed = [&](const sc::Error& e) {
        HandleSignedOutError(e);
        if (e.kind != sc::Error::Kind::NotSignedIn) return fail(Friendly(e), Retryable(e));
        Update([&](View& v) {
            v.installing = false;
            v.installFailed = true;
            v.installRetryable = false;
            v.installNeedsSignIn = true;
            v.installMessage = "Sign in to sample.cloud to apply " + title + " (free).";
        });
    };
    const sc::Target target = sc::Target::Asset(assetId);
    auto acquired = m_client->Acquire(target, acceptTerms);
    if (!acquired)
    {
        const sc::Error& e = acquired.error();
        if (e.Is("terms_not_accepted"))
        {
            Update([&](View& v) {
                v.installing = false;
                v.installMessage.clear();
                v.termsNeeded = true;
                v.termsUrl = sc::TermsUrl(e).empty() ? "https://sample.cloud/terms" : sc::TermsUrl(e);
                v.termsAssetId = assetId;
                v.termsTitle = title;
                v.termsProduct = productSlug;
            });
            return;
        }
        failed(e);
        return;
    }

    sc::LocalLibrary library(sc::PathFromUtf8(EffectiveLibraryRoot()), m_client->ApiBase());
    sc::DownloadOptions opt;
    opt.cancel = &m_cancelInstall;
    opt.onProgress = [this](const sc::DownloadProgress& p) { Update([&](View& v) { v.progress = p; }); };
    auto installed = m_client->Install(target, library, opt);
    if (!installed)
    {
        failed(installed.error());
        return;
    }
    const std::filesystem::path file = installed->MainFile();
    if (file.empty() || !installed->report.failures.empty())
    {
        if (installed->report.failures.empty())
            fail(title + " was downloaded but its file is missing", false);
        else
            fail("Could not download " + title + ": " + Friendly(installed->report.failures[0].error), Retryable(installed->report.failures[0].error));
        return;
    }
    // the user's own preset: which revision this is, so that an update knows what it replaces
    int revision = 0;
    bool mine = false;
    Read([&](const View& v) { mine = v.mine.count(assetId) > 0; });
    if (mine)
        if (auto a = m_client->GetAsset(assetId))
            if (const auto r = a->raw.find("revision"); r != a->raw.end() && r->is_number_integer()) revision = r->get<int>();
    Update([&](View& v) {
        v.installing = false;
        v.installFailed = false;
        v.installMessage.clear();
    });
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_load = PresetFile{sc::PathToUtf8(file), assetId, title, productSlug, revision};
    }
    if (m_requestMainThread) m_requestMainThread();
}

void CloudSession::AcceptTerms()
{
    std::string assetId, title, product;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_view.termsNeeded) return;
        assetId = m_view.termsAssetId;
        title = m_view.termsTitle;
        product = m_view.termsProduct;
        m_view.termsNeeded = false;
    }
    GetPreset(assetId, title, product, true);
}

void CloudSession::DeclineTerms()
{
    Update([](View& v) { v.termsNeeded = false; });
}

void CloudSession::CancelInstall() { m_cancelInstall = true; }

void CloudSession::ClearInstallMessage()
{
    Update([](View& v) {
        v.installMessage.clear();
        v.installFailed = false;
        v.installRetryable = false;
    });
}

void CloudSession::RetryInstall()
{
    std::optional<GetRequest> last;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        last = m_lastGet;
    }
    if (last) GetPreset(last->assetId, last->title, last->productSlug, last->acceptTerms);
}

// --- preset upload -------------------------------------------------------------------------------

void CloudSession::LoadUploadConfig()
{
    Update([](View& v) {
        v.uploadConfigLoading = true;
        v.uploadConfigError.clear();
        v.uploadConfigRetryable = false;
        v.uploadNeedsSignIn = false;
    });
    m_uploadJobs.Post([this] {
        int status = 0;
        auto r = m_client->Call("GET", "/v1/me/presets/upload-config", {}, nullptr, sc::Client::Auth::Required, {}, &status);
        if (!r) HandleSignedOutError(r.error());
        else LoadMine(); // the form offers to update the preset the sound came from
        Update([&](View& v) {
            v.uploadConfigLoading = false;
            if (r)
            {
                v.uploadConfig = ParseUploadConfig(*r);
                v.uploadConfigLoaded = true;
                // MCP render and listen play the same phrases
                if (!v.uploadConfig.phrases.phrases.empty()) RememberPhrases(v.uploadConfig.phrases);
                return;
            }
            // signed out: the sign-in prompt is the answer, and the config loads again after it
            if (r.error().kind == sc::Error::Kind::NotSignedIn) return;
            // a sign-in from before uploads existed has no presets:write
            if (r.error().status == 403) v.uploadNeedsSignIn = true;
            else if (r.error().status == 404) v.uploadConfigError = "sample.cloud does not take preset uploads yet";
            else
            {
                v.uploadConfigError = Friendly(r.error());
                v.uploadConfigRetryable = Retryable(r.error());
            }
        });
    });
}

void CloudSession::SignInForUploads()
{
    m_cancelSignIn = true;
    Update([](View& v) {
        v.uploadNeedsSignIn = false;
        v.uploadConfigLoaded = false;
    });
    m_accountJobs.Post([this] { (void)m_client->SignOut(); });
    SignIn();
}

void CloudSession::UploadPreset(PresetUpload upload)
{
    auto job = std::make_shared<PresetUpload>(std::move(upload));
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastUpload = job;
        m_view.uploading = true;
        m_view.uploadDone = false;
        m_view.uploadError.clear();
        m_view.uploadRetryable = false;
        m_view.uploadStage = "Starting the upload...";
        m_view.uploadIsUpdate = !job->assetId.empty();
        m_view.uploadedAssetId.clear();
        m_view.uploadedPageUrl.clear();
    }
    m_uploadJobs.Post([this, job] { RunUpload(*job); });
}

void CloudSession::RetryUpload()
{
    std::shared_ptr<PresetUpload> last;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        last = m_lastUpload;
    }
    if (last) UploadPreset(*last); // with its key: sample.cloud answers a repeat with the first upload
}

void CloudSession::ClearUpload()
{
    Update([](View& v) {
        v.uploadDone = false;
        v.uploadError.clear();
        v.uploadRetryable = false;
        v.uploadStage.clear();
    });
}

bool CloudSession::Pause(std::chrono::milliseconds time)
{
    const auto until = std::chrono::steady_clock::now() + time;
    while (!m_quitting && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return !m_quitting;
}

void CloudSession::RunUpload(PresetUpload& u)
{
    if (u.key.empty()) u.key = RandomKey();
    auto stage = [&](const char* s) { Update([&](View& v) { v.uploadStage = s; }); };
    auto fail = [&](std::string msg, bool retryable) {
        Update([&](View& v) {
            v.uploading = false;
            v.uploadError = std::move(msg);
            v.uploadRetryable = retryable;
            v.uploadStage.clear();
        });
    };
    auto failWith = [&](const sc::Error& e) {
        HandleSignedOutError(e);
        if (e.status == 403 && e.code == "http_403")
        {
            Update([](View& v) { v.uploadNeedsSignIn = true; });
            return fail("Sign in again to allow uploads from Chameleon", false);
        }
        fail(Friendly(e), Retryable(e));
    };

    // A deploy of sample.cloud answers 502 for some seconds: wait it out before asking the user.
    auto call = [&](const char* method, const std::string& path, const nlohmann::json& body, const std::string& key) {
        const auto patience = std::chrono::steady_clock::now() + std::chrono::seconds(40);
        for (;;)
        {
            auto r = m_client->Call(method, path, {}, body, sc::Client::Auth::Required, key);
            if (r || !Retryable(r.error()) || r.error().status == 429 || std::chrono::steady_clock::now() >= patience) return r;
            stage("sample.cloud is not answering, trying again...");
            if (!Pause(std::chrono::seconds(3))) return r;
        }
    };

    // the first credit goes to the account (409: it was set meanwhile, on the site)
    if (!u.setAuthorName.empty())
    {
        stage("Saving your author name...");
        auto r = call("PUT", "/v1/me/author-name", {{"author_name", u.setAuthorName}}, {});
        if (!r && r.error().status != 409) return failWith(r.error());
        Update([&](View& v) {
            if (v.uploadConfig.authorName.empty()) v.uploadConfig.authorName = u.setAuthorName;
        });
    }

    stage("Uploading...");
    auto created = call("POST", "/v1/me/presets/uploads", UploadRequestBody(u), u.key);
    if (!created)
    {
        if (!Retryable(created.error())) u.key.clear(); // a refusal is remembered under its key
        if (created.error().Is("revision_conflict"))
        {
            LoadMine(); // the form says so and the next try replaces what is there now
            HandleSignedOutError(created.error());
            return fail("The preset was changed on sample.cloud meanwhile. Update again to replace that version, or upload the sound as a new preset.", false);
        }
        return failWith(created.error());
    }
    const std::string id = JsonString(*created, "id");
    if (id.empty()) return fail("sample.cloud gave an unexpected answer", true);

    if (!m_transport) m_transport = sc::MakeDefaultTransport();
    if (const auto files = created->find("files"); files != created->end() && files->is_array())
        for (const auto& f : *files)
        {
            const std::string role = JsonString(f, "role");
            const auto* file = UploadFileBytes(u, role);
            if (!file) return fail("sample.cloud asked for a file Chameleon did not make (" + role + ")", false);
            const auto& bytes = *file;
            sc::HttpRequest rq;
            rq.method = "PUT";
            rq.url = JsonString(f, "put_url");
            rq.timeoutSeconds = 60;
            if (const auto h = f.find("headers"); h != f.end() && h->is_object())
                for (const auto& [k, val] : h->items())
                    if (val.is_string()) rq.headers.emplace_back(k, val.get<std::string>());
            rq.body.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            auto put = m_transport->Send(rq);
            if (!put) return fail("Cannot reach sample.cloud (" + put.error().message + ")", true);
            if (!put->IsSuccess() && put->status < 500) u.key.clear(); // the signed address ran out: the next try gets new ones
            if (!put->IsSuccess()) return fail("The upload was refused (HTTP " + std::to_string(put->status) + ")", put->status == 403 || put->status >= 500);
        }

    stage("Checking the preset...");
    auto done = call("POST", "/v1/me/presets/uploads/" + id + "/complete", nlohmann::json::object(), {});
    if (!done) return failWith(done.error());

    // the worker checks the file and levels the preview: seconds, more when the queue is busy
    stage("sample.cloud is making the preset...");
    const auto until = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    while (std::chrono::steady_clock::now() < until)
    {
        if (!Pause(std::chrono::seconds(1))) return;
        auto st = m_client->Call("GET", "/v1/me/presets/uploads/" + id, {}, nullptr, sc::Client::Auth::Required);
        if (!st)
        {
            if (Retryable(st.error())) continue;
            return failWith(st.error());
        }
        const std::string s = JsonString(*st, "status");
        if (s == "failed")
        {
            const std::string why = JsonString(*st, "error");
            return fail(why.empty() ? "sample.cloud could not take this preset" : "sample.cloud could not take this preset: " + why, false);
        }
        if (s == "ready")
        {
            const int revision = st->contains("revision") && (*st)["revision"].is_number_integer() ? (*st)["revision"].get<int>() : 1;
            const std::string madeId = JsonString(*st, "asset_id");
            LoadMine();
            Update([&](View& v) {
                v.uploading = false;
                v.uploadDone = true;
                v.uploadedUpdate = !u.assetId.empty();
                v.uploadedRevision = revision;
                v.uploadStage.clear();
                v.uploadedAssetId = JsonString(*st, "asset_id");
                v.uploadedPageUrl = JsonString(*st, "page_url");
                const auto own = v.mine.find(madeId);
                v.uploadedPublic = u.assetId.empty() || own == v.mine.end() ? u.makePublic : own->second.IsPublic();
                v.uploadedTitle = u.title;
                v.uploadedSynth = u.pluginName;
                v.uploadedCategory = u.category;
                v.uploadedPreview = !u.previewWav.empty();
                v.uploadConfig.uploadsToday += 1;
                v.uploadConfig.usedBytes += int64_t(u.preset.size() + u.previewWav.size());
                ++v.catalogVersion; // the counts and results shown are from before it
            });
            AddNews({true, false, madeId, u.title, revision});
            // a synth's first preset puts it in the list of synths with presets
            LoadProducts();
            return;
        }
    }
    fail("sample.cloud is taking long: the preset will show up in your account when it is ready", false);
}

std::string CloudSession::Describe(const sc::Error& e) { return Friendly(e); }

std::optional<CloudSession::PresetFile> CloudSession::TakeLoad()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto r = std::move(m_load);
    m_load.reset();
    return r;
}

// --- marks: hearts (favorites) and likes or dislikes (ratings) ------------------------------------

void CloudSession::RequestMarks()
{
    Update([this](View&) { m_marksWanted = true; });
    m_markJobs.Post([this] { RunMarks(); });
}

void CloudSession::SetVote(const std::string& assetId, int vote)
{
    if (assetId.empty()) return;
    vote = vote > 0 ? 1 : vote < 0 ? -1 : 0;
    Update([&](View& v) {
        auto& c = m_markChanges[assetId];
        if (!c.prevVote)
        {
            const auto it = v.votes.find(assetId);
            c.prevVote = it == v.votes.end() ? 0 : it->second;
        }
        c.vote = vote;
        if (vote == 0)
            v.votes.erase(assetId);
        else
            v.votes[assetId] = vote;
        v.marksError.clear();
    });
    m_markJobs.Post([this] { RunMarks(); });
}

void CloudSession::SetOwnTags(View& v, const std::string& assetId, std::vector<std::string> own)
{
    std::sort(own.begin(), own.end());
    own.erase(std::unique(own.begin(), own.end()), own.end());
    // the tag list counts the presets found: one of them changes its tags
    if (std::any_of(v.results.begin(), v.results.end(), [&](const sc::Asset& a) { return a.id == assetId; }))
    {
        if (const auto it = v.ownTags.find(assetId); it != v.ownTags.end())
            for (const auto& t : it->second)
                if (const auto n = v.tagCounts.find(t); n != v.tagCounts.end() && --n->second <= 0) v.tagCounts.erase(n);
        for (const auto& t : own) ++v.tagCounts[t];
    }
    if (own.empty())
        v.ownTags.erase(assetId);
    else
        v.ownTags[assetId] = std::move(own);
}

void CloudSession::ChangeOwnTags(const std::string& assetId, const std::vector<std::string>& add, const std::vector<std::string>& remove)
{
    if (assetId.empty() || (add.empty() && remove.empty())) return;
    Update([&](View& v) {
        auto& c = m_markChanges[assetId];
        const auto it = v.ownTags.find(assetId);
        std::vector<std::string> own = it == v.ownTags.end() ? std::vector<std::string>() : it->second;
        if (!c.prevOwn) c.prevOwn = own;
        const auto drop = [](std::vector<std::string>& l, const std::string& t) { l.erase(std::remove(l.begin(), l.end(), t), l.end()); };
        for (const auto& t : remove)
        {
            drop(c.addTags, t);
            drop(c.removeTags, t);
            c.removeTags.push_back(t);
        }
        for (const auto& t : add)
        {
            drop(c.addTags, OppositeVoice(t)); // the server takes both at once for a mistake
            drop(c.addTags, t);
            drop(c.removeTags, t);
            c.addTags.push_back(t);
            drop(v.recentTags, t);
            v.recentTags.insert(v.recentTags.begin(), t);
        }
        SetOwnTags(v, assetId, WithTagChanges(std::move(own), add, remove));
        v.marksError.clear();
    });
    m_markJobs.Post([this] { RunMarks(); });
}

void CloudSession::SetHeart(const std::string& assetId, bool on)
{
    if (assetId.empty()) return;
    Update([&](View& v) {
        auto& c = m_markChanges[assetId];
        if (!c.prevHeart) c.prevHeart = v.hearted.count(assetId) > 0;
        c.heart = on;
        if (on)
        {
            v.hearted.insert(assetId);
            // the list of hearted presets needs no request for it
            for (const auto& a : v.results)
                if (a.id == assetId) m_heartedAssets[assetId] = a;
        }
        else
            v.hearted.erase(assetId);
        v.marksError.clear();
    });
    m_markJobs.Post([this] { RunMarks(); });
}

// --- the user's own presets ----------------------------------------------------------------------

void CloudSession::LoadMine()
{
    auto r = m_client->Call("GET", "/v1/me/presets", {}, nullptr, sc::Client::Auth::Required);
    if (!r) return HandleSignedOutError(r.error());
    auto mine = ParseMyPresets(*r);
    Update([&](View& v) {
        v.mine = std::move(mine);
        v.mineLoaded = true;
    });
}

void CloudSession::AddNews(PresetNews news)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_news.push_back(std::move(news));
    }
    if (m_requestMainThread) m_requestMainThread();
}

std::optional<CloudSession::PresetNews> CloudSession::TakePresetNews()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_news.empty()) return std::nullopt;
    PresetNews n = std::move(m_news.front());
    m_news.erase(m_news.begin());
    return n;
}

void CloudSession::ClearDeleteError()
{
    Update([](View& v) { v.deleteError.clear(); });
}

void CloudSession::DeletePreset(const std::string& assetId)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_view.deletingId.empty() || !m_view.mine.count(assetId)) return; // one at a time, only the user's own
        m_view.deletingId = assetId;
        m_view.deleteError.clear();
    }
    m_deleteJobs.Post([this, assetId] {
        auto r = m_client->Call("DELETE", "/v1/me/presets/" + assetId, {}, nullptr, sc::Client::Auth::Required);
        // 404: deleted already, on the site or by a request whose answer was lost
        if (!r && r.error().status != 404)
        {
            HandleSignedOutError(r.error());
            const std::string why = r.error().status == 403 ? "Your sign-in does not allow it. Sign out and in again in Settings." : Friendly(r.error());
            Update([&](View& v) {
                v.deletingId.clear();
                v.deleteError = why;
                v.deleteRetryable = Retryable(r.error());
            });
            return;
        }
        Update([&](View& v) {
            v.deletingId.clear();
            v.mine.erase(assetId);
            v.hearted.erase(assetId);
            v.votes.erase(assetId);
            m_heartedAssets.erase(assetId);
            v.results.erase(std::remove_if(v.results.begin(), v.results.end(), [&](const sc::Asset& a) { return a.id == assetId; }), v.results.end());
            ++v.deleted;
            ++v.catalogVersion; // the counts are from before it
        });
        AddNews({false, true, assetId, {}, 0});
    });
}

void CloudSession::LoadAllTags()
{
    bool known = false;
    Update([&](View& v) { known = !v.allTags.empty(); });
    if (known) return;
    m_tagJobs.Post([this] {
        auto r = m_client->Call("GET", "/v1/assets", {{"kind", "preset"}, {"include", "facets"}, {"limit", "1"}}, nullptr, sc::Client::Auth::None);
        if (!r) return; // the tags of the presets found will do
        const auto facets = r->find("facets");
        if (facets == r->end() || !facets->is_object()) return;
        const auto tags = facets->find("tag");
        if (tags == facets->end() || !tags->is_object()) return;
        std::map<std::string, int64_t> all;
        for (const auto& [tag, n] : tags->items())
            if (n.is_number_integer()) all[tag] = n.get<int64_t>();
        Update([&](View& v) { v.allTags = std::move(all); });
    });
}

/// A genre with patterns, and the one it stands under.
static void AddGenre(std::set<std::string>& used, const std::string& id)
{
    used.insert(id);
    used.insert(id.substr(0, id.find('/')));
}

/// The genres a list of patterns says there are any of, whatever its filters; null from an older server.
static std::shared_ptr<const std::set<std::string>> UsedGenres(const nlohmann::json& list)
{
    const auto genres = list.find("genres");
    if (genres == list.end() || !genres->is_array()) return nullptr;
    auto used = std::make_shared<std::set<std::string>>();
    for (const auto& g : *genres)
        if (const std::string id = JsonString(g, "genre"); !id.empty()) AddGenre(*used, id);
    return used;
}

void CloudSession::LoadPatterns(const PatternFilters& filters, bool more)
{
    std::string cursor;
    Update([&](View& v) {
        if (more) cursor = v.patternsCursor;
        if (v.patternFilters.mine != filters.mine) ForgetPatterns(v); // not the library's under the user's own
        v.patternFilters = filters;
        v.patternsLoading = true;
        v.patternsError.clear();
        v.patternsRetryable = false;
    });
    m_patternJobs.Post([this, filters, more, cursor] {
        std::vector<std::pair<std::string, std::string>> q = {{"limit", "100"}};
        const auto add = [&](const char* name, const std::string& value) {
            if (!value.empty()) q.push_back({name, value});
        };
        add("q", filters.query);
        add("role", filters.role);
        add("genre", filters.genre);
        add("scale", filters.scale);
        add("voices", filters.voices);
        add("timing", filters.timing);
        std::string controllers;
        for (const auto& c : filters.controllers) controllers += (controllers.empty() ? "" : ",") + c;
        add("controller", controllers);
        if (filters.bars > 0) add("bars", std::to_string(filters.bars));
        if (filters.rolled) add("rolled", "true");
        add("cursor", cursor);
        int status = 0;
        auto r = m_client->Call("GET", filters.mine ? "/v1/me/patterns" : "/v1/patterns", q, nullptr,
                                filters.mine ? sc::Client::Auth::Required : sc::Client::Auth::None, {}, &status);
        if (!r && filters.mine) HandleSignedOutError(r.error());
        const bool legacy = !r && filters.mine && status == 404; // a server without that address
        auto genres = r ? UsedGenres(*r) : nullptr;
        std::vector<std::shared_ptr<const Pattern>> found;
        if (r)
            if (const auto data = r->find("data"); data != r->end() && data->is_array())
                for (const auto& one : *data)
                    if (auto p = ParsePattern(one)) found.push_back(std::make_shared<const Pattern>(std::move(*p)));
        Update([&](View& v) {
            if (v.patternFilters != filters) return; // a newer request is on its way
            v.patternsLoading = false;
            v.patternsLoaded = true;
            if (filters.mine && (r || legacy)) v.ownPatternsLegacy = legacy;
            if (legacy) return;
            if (genres) (filters.mine ? v.ownGenres : v.libraryGenres) = genres;
            if (!r)
            {
                v.patternsError = Friendly(r.error());
                v.patternsRetryable = Retryable(r.error());
                v.patternsErrorMore = more;
                if (more) return;
                v.patterns = std::make_shared<std::vector<std::shared_ptr<const Pattern>>>();
                v.patternsMore = false;
                v.patternsTotal = -1;
                return;
            }
            auto all = std::make_shared<std::vector<std::shared_ptr<const Pattern>>>();
            if (more) *all = *v.patterns;
            all->insert(all->end(), found.begin(), found.end());
            v.patterns = std::move(all);
            v.patternsCursor = JsonString(*r, "next_cursor");
            const auto has = r->find("has_more");
            v.patternsMore = has != r->end() && has->is_boolean() && has->get<bool>() && !v.patternsCursor.empty();
            if (const auto total = r->find("total"); total != r->end() && total->is_number_integer()) v.patternsTotal = total->get<int64_t>();
        });
    });
}

void CloudSession::LoadPatternGenres()
{
    bool known = false;
    Update([&](View& v) { known = !v.patternGenres->empty(); });
    if (known) return;
    m_genreJobs.Post([this] {
        auto r = m_client->Call("GET", "/v1/taxonomies/genres", {}, nullptr, sc::Client::Auth::None);
        if (!r) return;
        std::vector<PatternGenre> all;
        if (const auto data = r->find("data"); data != r->end() && data->is_array())
            for (const auto& g : *data)
            {
                PatternGenre one{JsonString(g, "id"), JsonString(g, "label"), 0};
                one.depth = one.id.find('/') == std::string::npos ? 0 : 1;
                if (!one.id.empty() && !one.label.empty()) all.push_back(std::move(one));
            }
        if (all.empty()) return;
        Update([&](View& v) { v.patternGenres = std::make_shared<std::vector<PatternGenre>>(std::move(all)); });

        // Which of them have patterns every list says itself (LoadPatterns). A server from before that:
        // a library of a few pages is looked through for them, of a larger one all genres are shown.
        std::set<std::string> used;
        std::string cursor;
        for (int page = 0; page < 4 && !m_quitting; ++page)
        {
            std::vector<std::pair<std::string, std::string>> q = {{"limit", page ? "200" : "1"}};
            if (!cursor.empty()) q.push_back({"cursor", cursor});
            auto p = m_client->Call("GET", "/v1/patterns", q, nullptr, sc::Client::Auth::None);
            if (!p) return;
            if (auto said = UsedGenres(*p))
            {
                Update([&](View& v) { v.libraryGenres = std::move(said); });
                return;
            }
            if (const auto data = p->find("data"); data != p->end() && data->is_array())
                for (const auto& one : *data)
                    if (const auto genres = one.find("genres"); genres != one.end() && genres->is_array())
                        for (const auto& g : *genres)
                            if (g.is_string()) AddGenre(used, g.get<std::string>());
            cursor = JsonString(*p, "next_cursor");
            if (!cursor.empty()) continue;
            Update([&](View& v) { v.libraryGenres = std::make_shared<std::set<std::string>>(std::move(used)); });
            return;
        }
    });
}

void CloudSession::ClearMarksError()
{
    Update([](View& v) { v.marksError.clear(); });
}

void CloudSession::RunMarks()
{
    for (;;)
    {
        bool load = false;
        std::map<std::string, MarkChange> changes;
        Update([&](View&) {
            load = m_marksWanted;
            m_marksWanted = false;
            changes.swap(m_markChanges);
        });
        if (!load && changes.empty()) return;
        if (load)
        {
            LoadMarks();
            LoadMine();
        }
        for (const auto& [id, c] : changes)
        {
            std::optional<sc::Error> failed;
            if (c.vote && c.vote != c.prevVote)
            {
                // a field left out keeps its value: the user's stars on the site stay
                const nlohmann::json body = {{"vote", *c.vote == 0 ? nlohmann::json(nullptr) : nlohmann::json(*c.vote)}};
                auto r = m_client->Call("PUT", "/v1/me/ratings/asset/" + id, {}, body, sc::Client::Auth::Required);
                if (!r) failed = r.error();
            }
            if (!failed && c.heart && c.heart != c.prevHeart)
            {
                auto r = m_client->Call(*c.heart ? "PUT" : "DELETE", "/v1/me/favorites/asset/" + id, {}, nullptr, sc::Client::Auth::Required);
                if (!r) failed = r.error();
            }
            const bool marked = !failed;
            if (!failed && (!c.addTags.empty() || !c.removeTags.empty()))
            {
                auto r = m_client->Call("PATCH", "/v1/me/tags/asset/" + id, {}, nlohmann::json{{"add", c.addTags}, {"remove", c.removeTags}}, sc::Client::Auth::Required);
                if (!r)
                    failed = r.error();
                else
                    Update([&](View& v) {
                        const auto pub = JsonStrings(*r, "tags");
                        for (auto& a : v.results)
                            if (a.id == id) a.tags = pub;
                        if (const auto it = m_heartedAssets.find(id); it != m_heartedAssets.end()) it->second.tags = pub;
                        const auto next = m_markChanges.find(id); // changed again since
                        auto own = JsonStrings(*r, "own");
                        if (next != m_markChanges.end())
                        {
                            if (next->second.prevOwn) next->second.prevOwn = own;
                            own = WithTagChanges(std::move(own), next->second.addTags, next->second.removeTags);
                        }
                        SetOwnTags(v, id, std::move(own));
                    });
            }
            if (!failed) continue;
            HandleSignedOutError(*failed);
            const std::string message = marked ? TagError(*failed) : MarkError(*failed);
            Update([&](View& v) {
                v.marksError = message;
                if (m_markChanges.count(id)) return; // clicked again since: that click decides
                if (c.prevOwn && v.ownTagsKnown) SetOwnTags(v, id, *c.prevOwn);
                if (marked) return;
                if (c.vote && c.prevVote)
                {
                    if (*c.prevVote == 0)
                        v.votes.erase(id);
                    else
                        v.votes[id] = *c.prevVote;
                }
                if (c.heart && c.prevHeart)
                {
                    if (*c.prevHeart)
                        v.hearted.insert(id);
                    else
                        v.hearted.erase(id);
                }
            });
        }
    }
}

bool CloudSession::LoadMarks()
{
    using Query = std::vector<std::pair<std::string, std::string>>;
    auto targetId = [](const nlohmann::json& x) {
        const auto t = x.find("target");
        return t != x.end() && t->is_object() ? JsonString(*t, "id") : std::string();
    };
    // both lists are pages of up to 500; a cap keeps a huge library from blocking the marks
    auto pages = [&](const std::string& path, const std::function<void(const nlohmann::json&)>& take) -> std::optional<sc::Error> {
        std::string cursor;
        for (int page = 0; page < 20; ++page)
        {
            Query q{{"type", "asset"}, {"limit", "500"}};
            if (!cursor.empty()) q.push_back({"cursor", cursor});
            auto r = m_client->Call("GET", path, q, nullptr, sc::Client::Auth::Required);
            if (!r) return r.error();
            if (const auto d = r->find("data"); d != r->end() && d->is_array())
                for (const auto& x : *d)
                    if (x.is_object()) take(x);
            const auto more = r->find("has_more");
            cursor = JsonString(*r, "next_cursor");
            if (more == r->end() || !more->is_boolean() || !more->get<bool>() || cursor.empty()) break;
        }
        return std::nullopt;
    };
    std::set<std::string> hearted;
    std::map<std::string, int> votes;
    auto err = pages("/v1/me/favorites", [&](const nlohmann::json& x) {
        if (auto id = targetId(x); !id.empty()) hearted.insert(std::move(id));
    });
    if (!err)
        err = pages("/v1/me/ratings", [&](const nlohmann::json& x) {
            const auto vote = x.find("vote");
            if (vote == x.end() || !vote->is_number_integer() || vote->get<int>() == 0) return; // stars only
            if (auto id = targetId(x); !id.empty()) votes[id] = vote->get<int>() > 0 ? 1 : -1;
        });
    std::map<std::string, std::vector<std::string>> ownTags;
    std::vector<std::string> recentTags;
    bool ownTagsKnown = false;
    if (!err)
    {
        auto r = m_client->Call("GET", "/v1/me/tags", {}, nullptr, sc::Client::Auth::Required);
        if (r)
        {
            ownTagsKnown = true;
            recentTags = JsonStrings(*r, "recent");
            if (const auto d = r->find("data"); d != r->end() && d->is_array())
                for (const auto& x : *d)
                    if (x.is_object())
                        if (auto tags = JsonStrings(x, "tags"); !tags.empty()) ownTags[JsonString(x, "asset_id")] = std::move(tags);
        }
        else if (r.error().status != 404) // a server without own tags
            err = r.error();
    }
    if (err)
    {
        HandleSignedOutError(*err);
        if (err->kind == sc::Error::Kind::NotSignedIn) return false;
        Update([&](View& v) { v.marksError = "Cannot load your hearts and likes: " + Friendly(*err); });
        return false;
    }
    Update([&](View& v) {
        v.hearted = std::move(hearted);
        v.votes = std::move(votes);
        // a search made before they were known did not look at them
        if (v.ownTags.empty() && !ownTags.empty()) ++v.catalogVersion;
        v.ownTags = std::move(ownTags);
        v.ownTagsKnown = ownTagsKnown;
        if (!recentTags.empty()) v.recentTags = std::move(recentTags); // a server without them: those of this window
        // clicks not sent yet stay as clicked
        for (const auto& [id, c] : m_markChanges)
        {
            if (c.vote)
            {
                if (*c.vote == 0)
                    v.votes.erase(id);
                else
                    v.votes[id] = *c.vote;
            }
            if (c.heart)
            {
                if (*c.heart)
                    v.hearted.insert(id);
                else
                    v.hearted.erase(id);
            }
            if (c.prevOwn)
            {
                const auto it = v.ownTags.find(id);
                auto own = WithTagChanges(it == v.ownTags.end() ? std::vector<std::string>() : it->second, c.addTags, c.removeTags);
                if (own.empty())
                    v.ownTags.erase(id);
                else
                    v.ownTags[id] = std::move(own);
            }
        }
        v.marksLoaded = true;
    });
    return true;
}

void CloudSession::SearchHearted(const SearchFilters& filters)
{
    auto finish = [&](const std::function<void(View&)>& f) {
        Update([&](View& v) {
            if (v.filters != filters) return;
            v.searching = false;
            v.searched = true;
            v.hasMore = false;
            v.nextCursor.clear();
            f(v);
        });
    };
    auto fail = [&](const std::string& error, bool retryable) {
        finish([&](View& v) {
            v.searchError = error;
            v.searchRetryable = retryable;
            v.results.clear();
            v.total = -1;
        });
    };
    if (!m_client->IsSignedIn()) return fail("Sign in to see the presets you hearted", false);
    bool loaded = false;
    Read([&](const View& v) { loaded = v.marksLoaded; });
    if (!loaded && !LoadMarks())
    {
        std::string error;
        Read([&](const View& v) { error = v.marksError; });
        return fail(error.empty() ? "Cannot load your hearts" : error, true);
    }
    std::vector<std::string> ids;
    std::map<std::string, std::vector<std::string>> ownTags;
    Read([&](const View& v) {
        ids.assign(v.hearted.begin(), v.hearted.end());
        ownTags = v.ownTags;
    });

    // the hearted presets: from the cache, the rest one by one (a heart list is short)
    std::vector<sc::Asset> assets;
    for (const auto& id : ids)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_view.filters != filters) return; // a newer search
            if (const auto it = m_heartedAssets.find(id); it != m_heartedAssets.end())
            {
                assets.push_back(it->second);
                continue;
            }
        }
        auto a = m_client->GetAsset(id);
        if (!a)
        {
            if (a.error().status == 404 || a.error().status == 410) continue; // gone from the catalog
            return fail(Friendly(a.error()), Retryable(a.error()));
        }
        Update([&](View&) { m_heartedAssets[id] = *a; });
        assets.push_back(std::move(*a));
    }

    // the search box: every word somewhere in the title, author, category or tags
    std::vector<std::string> words;
    {
        std::istringstream in(LowerAscii(filters.q));
        for (std::string w; in >> w;) words.push_back(w);
    }
    const std::set<std::string> plugins(filters.plugins.begin(), filters.plugins.end());
    const auto& counted = filters.installed.empty() ? filters.plugins : filters.installed;
    const std::set<std::string> installed(counted.begin(), counted.end());
    std::vector<sc::Asset> items;
    std::map<std::string, int64_t> pluginCounts, categoryCounts;
    for (auto& a : assets)
    {
        if (a.kind != "preset") continue;
        const auto [slug, category] = PresetSlugAndCategory(a);
        std::string text = a.title + " " + PresetAuthor(a) + " " + category;
        for (const auto& t : a.tags) text += " " + t;
        text = LowerAscii(text);
        if (!std::all_of(words.begin(), words.end(), [&](const std::string& w) { return text.find(w) != std::string::npos; })) continue;
        if (!installed.count(slug)) continue;
        if (!filters.author.empty() && LowerAscii(PresetAuthor(a)) != LowerAscii(filters.author)) continue;
        std::vector<std::string> all = a.tags;
        if (const auto own = ownTags.find(a.id); own != ownTags.end()) all.insert(all.end(), own->second.begin(), own->second.end());
        const auto tagged = [&](const std::string& t) {
            return std::any_of(all.begin(), all.end(), [&](const std::string& x) { return LowerAscii(x) == LowerAscii(t); });
        };
        if (!std::all_of(filters.tags.begin(), filters.tags.end(), tagged) || std::any_of(filters.notTags.begin(), filters.notTags.end(), tagged)) continue;
        // as in Search, the counts of a list leave out its own filter
        const bool ofSynth = plugins.count(slug) > 0;
        const bool ofCategory = filters.category.empty() || LowerAscii(category) == LowerAscii(filters.category);
        if (ofCategory) ++pluginCounts[slug];
        if (ofSynth && !category.empty()) ++categoryCounts[category];
        if (!ofSynth || !ofCategory) continue;
        items.push_back(std::move(a));
    }
    SortPresets(items, filters.sort, filters.sort != PresetSort::Default && filters.descending);
    finish([&](View& v) {
        v.searchError.clear();
        v.searchRetryable = false;
        v.total = int64_t(items.size());
        v.results = std::move(items);
        v.pluginCounts = std::move(pluginCounts);
        v.pluginCountsKnown = true;
        v.categoryCounts = std::move(categoryCounts);
        CountTags(v);
    });
}

} // namespace scc
