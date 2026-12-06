#include "cloud_session.h"

#include "plugin_info.h"
#include "settings.h"

#include <algorithm>
#include <cctype>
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
    case sc::Error::Kind::Api: return e.status == 0 || e.status == 408 || e.status == 429 || e.status >= 500;
    default: return false;
    }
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
} // namespace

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
    m_cancelSignIn = true;
    m_cancelInstall = true;
    m_installJobs.Stop();
    m_accountJobs.Stop();
    m_productJobs.Stop();
    m_searchJobs.Stop();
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
        auto da = m_client->StartDeviceAuthorization();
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
    });
}

void CloudSession::CancelSignIn() { m_cancelSignIn = true; }

void CloudSession::SignOut()
{
    m_cancelSignIn = true;
    m_accountJobs.Post([this] {
        (void)m_client->SignOut();
        Update([](View& v) {
            v.account = Account::SignedOut;
            v.userName.clear();
            v.accountMessage.clear();
        });
    });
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
        q.sort = filters.q.empty() ? "title" : "";
        q.limit = 60;
        q.cursor = cursor;
        q.includeFacets = !more && filters.category.empty();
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
            std::stable_sort(items.begin(), items.end(), [](const sc::Asset& a, const sc::Asset& b) {
                return std::lexicographical_compare(a.title.begin(), a.title.end(), b.title.begin(), b.title.end(), [](char x, char y) {
                    return std::tolower(static_cast<unsigned char>(x)) < std::tolower(static_cast<unsigned char>(y));
                });
            });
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
                if (filters.category.empty()) v.categoryCounts = std::move(categoryCounts);
            });
            return;
        }
        auto page = m_client->SearchAssets(q);
        // with a category open, the counts come from a second request without it
        std::optional<sc::Result<sc::Page<sc::Asset>>> counts;
        if (!more && !filters.category.empty() && page)
        {
            sc::AssetQuery c = q;
            c.extra = {{"plugin", plugins}};
            c.includeFacets = true;
            c.limit = 1;
            c.cursor.clear();
            counts = m_client->SearchAssets(c);
        }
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
            const sc::Page<sc::Asset>* withFacets = counts ? (*counts ? &**counts : nullptr) : (more ? nullptr : &*page);
            if (!more) v.total = page->total ? *page->total : -1;
            if (withFacets)
            {
                auto facet = [&](const char* name) {
                    const auto it = withFacets->facets.find(name);
                    return it != withFacets->facets.end() ? it->second : std::map<std::string, int64_t>{};
                };
                v.pluginCounts = facet("plugin");
                v.categoryCounts = facet("preset_category");
            }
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
        HandleSignedOutError(e);
        fail(Friendly(e), Retryable(e));
        return;
    }

    sc::LocalLibrary library(sc::PathFromUtf8(EffectiveLibraryRoot()), m_client->ApiBase());
    sc::DownloadOptions opt;
    opt.cancel = &m_cancelInstall;
    opt.onProgress = [this](const sc::DownloadProgress& p) { Update([&](View& v) { v.progress = p; }); };
    auto installed = m_client->Install(target, library, opt);
    if (!installed)
    {
        HandleSignedOutError(installed.error());
        fail(Friendly(installed.error()), Retryable(installed.error()));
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
    Update([&](View& v) {
        v.installing = false;
        v.installFailed = false;
        v.installMessage.clear();
    });
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_load = PresetFile{sc::PathToUtf8(file), assetId, title, productSlug};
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

std::optional<CloudSession::PresetFile> CloudSession::TakeLoad()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto r = std::move(m_load);
    m_load.reset();
    return r;
}

} // namespace scc
