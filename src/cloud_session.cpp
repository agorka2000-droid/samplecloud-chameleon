#include "cloud_session.h"

#include "settings.h"

#include "plugin_info.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace scp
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

// --- shared client -------------------------------------------------------------------------------

namespace
{
std::shared_ptr<sc::Client> SharedClient()
{
    // One client per process while any instance uses it; it goes away with the last instance
    // (not at DLL unload, where WinHTTP must not be shut down).
    static std::mutex mutex;
    static std::weak_ptr<sc::Client> weak;
    std::lock_guard<std::mutex> lock(mutex);
    if (auto c = weak.lock()) return c;
    sc::ClientConfig cfg;
    if (const char* api = std::getenv("SAMPLECLOUD_API"); api && *api) cfg.apiBase = api; // development servers
    cfg.clientId = SCP_OAUTH_CLIENT_ID;
    cfg.userAgent = "SampleCloudPlayer/" SCP_VERSION;
    cfg.tokenStore = sc::MakeDefaultTokenStore(SCP_NAME);
    auto c = std::make_shared<sc::Client>(cfg);
    weak = c;
    return c;
}

std::string LowerExt(const std::string& path)
{
    const size_t dot = path.find_last_of('.');
    const size_t slash = path.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
    std::string e = path.substr(dot);
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return e;
}

std::string Stem(const std::string& path)
{
    const size_t slash = path.find_last_of("/\\");
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of('.');
    return dot == std::string::npos ? name : name.substr(0, dot);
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
    return e.message.empty() ? e.ToString() : e.message;
}
} // namespace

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
    m_searchJobs.Stop();
    m_libraryJobs.Stop();
    m_infoJobs.Stop();
}

namespace
{
/// Where the catalog entry of an asset is kept for offline use; empty for an id that is not a plain
/// word.
std::filesystem::path AssetCachePath(const std::string& assetId)
{
    if (assetId.empty() || assetId.size() > 64) return {};
    for (unsigned char c : assetId)
        if (!std::isalnum(c) && c != '_' && c != '-') return {};
    return sc::LocalLibrary::DefaultRoot().parent_path() / "cache" / "assets" / (assetId + ".json");
}

bool SafeId(const std::string& id)
{
    if (id.empty() || id.size() > 64) return false;
    for (unsigned char c : id)
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
    return true;
}

std::string JsonString(const nlohmann::json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

/// A program's cover as the server lists it: the JPEG variant at about 300 px.
struct ArtRef
{
    std::string id, url;
    int size = 0;
    int64_t color = -1;
};

std::optional<ArtRef> ArtworkJpeg(const nlohmann::json& asset)
{
    const auto it = asset.find("artwork");
    if (it == asset.end() || !it->is_object()) return std::nullopt;
    const nlohmann::json& a = *it;
    ArtRef r;
    r.id = JsonString(a, "id");
    const std::string tmpl = JsonString(a, "url_template");
    if (!SafeId(r.id) || tmpl.empty()) return std::nullopt;
    if (const auto f = a.find("formats"); f != a.end() && f->is_array())
    {
        bool jpeg = false;
        for (const auto& x : *f) jpeg = jpeg || (x.is_string() && x.get<std::string>() == "jpeg");
        if (!jpeg) return std::nullopt;
    }
    // the smallest size of at least 256 px, else the largest there is
    if (const auto s = a.find("sizes"); s != a.end() && s->is_array())
        for (const auto& x : *s)
            if (x.is_number_integer())
            {
                const int v = x.get<int>();
                if ((r.size < 256 && v > r.size) || (v >= 256 && v < r.size)) r.size = v;
            }
    if (r.size <= 0) return std::nullopt;
    r.url = tmpl;
    auto replace = [&](const std::string& what, const std::string& with) {
        const size_t at = r.url.find(what);
        if (at != std::string::npos) r.url.replace(at, what.size(), with);
    };
    replace("{size}", std::to_string(r.size));
    replace("{format}", "jpeg");
    const std::string color = JsonString(a, "dominant_color");
    if (color.size() == 7 && color[0] == '#') r.color = std::strtoll(color.c_str() + 1, nullptr, 16);
    return r;
}
} // namespace

void CloudSession::LoadAssetInfo(const std::string& assetId)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_view.infoAssetId == assetId) return;
        m_view.infoAssetId = assetId;
        m_view.info.reset();
        m_view.infoLoading = !assetId.empty();
        m_view.infoArtPath.clear();
        m_view.infoArtColor = -1;
    }
    if (assetId.empty()) return;
    m_infoJobs.Post([this, assetId] {
        const std::filesystem::path cache = AssetCachePath(assetId);
        auto publish = [&](std::optional<sc::Asset> a, bool done) {
            Update([&](View& v) {
                if (v.infoAssetId != assetId) return; // another program was loaded meanwhile
                if (a) v.info = std::move(a);
                if (done) v.infoLoading = false;
            });
        };
        // the cover goes to the cache once, next to the asset's data
        auto fetchArt = [&](const nlohmann::json& raw) {
            const auto art = ArtworkJpeg(raw);
            if (!art || cache.empty()) return;
            const std::filesystem::path file = cache.parent_path().parent_path() / "art" / (art->id + "-" + std::to_string(art->size) + ".jpg");
            std::error_code ec;
            if (!std::filesystem::exists(file, ec))
            {
                sc::HttpRequest req;
                req.url = art->url;
                req.timeoutSeconds = 20;
                const auto resp = sc::MakeDefaultTransport()->Send(req);
                if (!resp || !resp->IsSuccess() || resp->body.empty()) return;
                std::filesystem::create_directories(file.parent_path(), ec);
                const auto tmp = std::filesystem::path(file).concat(".tmp");
                {
                    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                    out.write(resp->body.data(), std::streamsize(resp->body.size()));
                    if (!out) return;
                }
                std::filesystem::rename(tmp, file, ec);
                if (ec) return;
            }
            Update([&](View& v) {
                if (v.infoAssetId != assetId) return;
                v.infoArtPath = file.u8string();
                v.infoArtColor = art->color;
            });
        };
        // the copy on disk first, so the display fills in at once and offline
        if (!cache.empty())
        {
            std::ifstream in(cache, std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
            if (j.is_object())
            {
                publish(sc::ParseAsset(j), false);
                fetchArt(j);
            }
        }
        auto r = m_client->GetAsset(assetId);
        if (r)
        {
            fetchArt(r->raw);
            if (!cache.empty())
            {
                std::error_code ec;
                std::filesystem::create_directories(cache.parent_path(), ec);
                const auto tmp = std::filesystem::path(cache).concat(".tmp");
                {
                    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                    out << r->raw.dump();
                }
                std::filesystem::rename(tmp, cache, ec);
            }
            publish(std::move(*r), true);
        }
        else
            publish(std::nullopt, true);
    });
}

std::string CloudSession::AssetPageUrl(const std::string& assetId) { return "https://sample.cloud/sounds/" + assetId; }

std::string CloudSession::LibraryRoot() { return EffectiveLibraryRoot(); }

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
        v.library.clear();
        v.libraryLoaded = false;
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
            v.library.clear();
            v.libraryLoaded = false;
            v.accountMessage.clear();
        });
    });
}

void CloudSession::Search(const SearchFilters& filters, bool more)
{
    std::string cursor;
    bool needTaxonomy = false;
    Update([&](View& v) {
        if (more) cursor = v.nextCursor;
        v.filters = filters;
        v.searching = true;
        v.searchError.clear();
        needTaxonomy = v.instrumentTerms.empty();
    });
    m_searchJobs.Post([this, filters, more, cursor, needTaxonomy] {
        // The filter vocabulary, once (a failure leaves the lists empty: plain search still works).
        if (needTaxonomy)
            if (auto tx = m_client->GetTaxonomy("en"))
            {
                auto terms = [&](const char* slug) {
                    std::vector<Term> out;
                    for (const auto& f : *tx)
                        if (f.slug == slug)
                            for (const auto& t : f.terms) out.push_back({t.value, t.label, t.depth});
                    return out;
                };
                auto inst = terms("instrument"), character = terms("character"), genre = terms("genre");
                Update([&](View& v) {
                    v.instrumentTerms = std::move(inst);
                    v.characterTerms = std::move(character);
                    v.genreTerms = std::move(genre);
                });
            }

        sc::AssetQuery q;
        q.q = filters.q;
        q.kind = "program";
        if (!filters.instrument.empty()) q.instruments = {filters.instrument};
        if (!filters.character.empty()) q.attributes = {filters.character};
        if (!filters.genre.empty()) q.genres = {filters.genre};
        // inside a category A to Z, like a sampler's browser; the whole catalog, most popular first
        q.sort = !filters.q.empty() ? "" : (filters.instrument.empty() ? "popular" : "title");
        q.limit = 50;
        q.cursor = cursor;
        // The tree counts what the other filters leave, whatever category is open: with a category
        // open that takes a second request.
        q.includeFacets = !more && filters.instrument.empty();
        auto page = m_client->SearchAssets(q);
        std::optional<sc::Result<sc::Page<sc::Asset>>> counts;
        if (!more && !filters.instrument.empty() && page)
        {
            sc::AssetQuery c = q;
            c.instruments.clear();
            c.includeFacets = true;
            c.limit = 1;
            c.cursor.clear();
            counts = m_client->SearchAssets(c);
        }
        Update([&](View& v) {
            if (v.filters != filters) return; // a newer search is on its way
            v.searching = false;
            v.searched = true;
            if (!page)
            {
                v.searchError = Friendly(page.error());
                return;
            }
            if (!more) v.results.clear();
            for (auto& a : page->items) v.results.push_back(std::move(a));
            v.hasMore = page->hasMore && !page->nextCursor.empty();
            v.nextCursor = page->nextCursor;
            v.total = page->total ? *page->total : -1;
            const sc::Page<sc::Asset>* withFacets = counts ? (*counts ? &**counts : nullptr) : (more ? nullptr : &*page);
            if (withFacets)
            {
                const auto it = withFacets->facets.find("instrument");
                v.instrumentCounts = it != withFacets->facets.end() ? it->second : std::map<std::string, int64_t>{};
                v.allCount = withFacets->total ? *withFacets->total : -1;
            }
        });
    });
}

void CloudSession::LoadLibrary()
{
    Update([](View& v) {
        v.libraryLoading = true;
        v.libraryError.clear();
    });
    m_libraryJobs.Post([this] {
        std::vector<sc::LibraryItem> items;
        sc::LibraryQuery q;
        q.limit = 200;
        for (int page = 0; page < 10; ++page)
        {
            auto r = m_client->Library(q);
            if (!r)
            {
                HandleSignedOutError(r.error());
                Update([&](View& v) {
                    v.libraryLoading = false;
                    v.libraryError = Friendly(r.error());
                });
                return;
            }
            for (auto& item : r->items) items.push_back(std::move(item));
            if (!r->hasMore || r->nextCursor.empty()) break;
            q.cursor = r->nextCursor;
        }
        Update([&](View& v) {
            v.libraryLoading = false;
            v.libraryLoaded = true;
            v.library = std::move(items);
        });
    });
}

void CloudSession::Get(const sc::Target& target, const std::string& title, bool acceptTerms)
{
    m_cancelInstall = false;
    Update([&](View& v) {
        v.installing = true;
        v.installFailed = false;
        v.installTitle = title;
        v.installMessage = "Getting " + title + "...";
        v.progress = {};
        v.termsNeeded = false;
    });
    m_installJobs.Post([this, target, title, acceptTerms] { RunGet(target, title, acceptTerms); });
}

void CloudSession::RunGet(sc::Target target, std::string title, bool acceptTerms)
{
    auto fail = [&](const std::string& msg) {
        Update([&](View& v) {
            v.installing = false;
            v.installFailed = true;
            v.installMessage = msg;
        });
    };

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
                v.termsTarget = target;
                v.termsTitle = title;
            });
            return;
        }
        HandleSignedOutError(e);
        fail(Friendly(e));
        return;
    }

    sc::LocalLibrary library(sc::PathFromUtf8(EffectiveLibraryRoot()), m_client->ApiBase());
    sc::DownloadOptions opt;
    opt.cancel = &m_cancelInstall;
    opt.onProgress = [this](const sc::DownloadProgress& p) { Update([&](View& v) { v.progress = p; }); };
    Update([&](View& v) { v.installMessage = "Downloading " + title + "..."; });
    auto installed = m_client->Install(target, library, opt);
    if (!installed)
    {
        HandleSignedOutError(installed.error());
        fail(Friendly(installed.error()));
        return;
    }

    // Programs that are now on disk, with the asset each .sfz belongs to. Files a program
    // #includes may end in .sfz too (Karoryfer) but are not programs.
    std::vector<ProgramChoice> programs;
    for (const auto& f : installed->manifest.files)
    {
        if (f.IsInclude() || LowerExt(f.path) != ".sfz" || !installed->report.files.count(f.path)) continue;
        auto local = library.FilePath(installed->state, f.path);
        if (!local) continue;
        programs.push_back({sc::PathToUtf8(*local), Stem(f.path), f.assetId});
    }
    std::sort(programs.begin(), programs.end(), [](const ProgramChoice& a, const ProgramChoice& b) { return a.name < b.name; });

    const size_t failed = installed->report.failures.size();
    std::optional<ProgramChoice> load;
    if (target.type == sc::Target::Type::Asset)
    {
        for (const auto& p : programs)
            if (p.assetId == target.id) load = p;
        if (!load && programs.size() == 1) load = programs[0];
    }
    else if (programs.size() == 1)
        load = programs[0];

    Update([&](View& v) {
        v.installing = false;
        v.installFailed = failed > 0;
        if (failed)
            v.installMessage = std::to_string(failed) + " file(s) of " + title + " could not be downloaded: " +
                               Friendly(installed->report.failures[0].error);
        else if (load)
            v.installMessage.clear();
        else if (programs.empty())
            v.installMessage = title + " was downloaded but has no SFZ program";
        else
            v.installMessage.clear();
        if (!load && programs.size() > 1)
        {
            v.packTitle = title;
            v.packPrograms = programs;
        }
        if (v.libraryLoaded) v.libraryLoaded = false; // refresh: it may have gained an item
    });
    if (load)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_load = std::make_pair(load->path, load->assetId);
        }
        if (m_requestMainThread) m_requestMainThread();
    }
}

void CloudSession::AcceptTerms()
{
    sc::Target target;
    std::string title;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_view.termsNeeded) return;
        target = m_view.termsTarget;
        title = m_view.termsTitle;
        m_view.termsNeeded = false;
    }
    Get(target, title, true);
}

void CloudSession::DeclineTerms()
{
    Update([](View& v) { v.termsNeeded = false; });
}

void CloudSession::CancelInstall() { m_cancelInstall = true; }

void CloudSession::ClearPackPrograms()
{
    Update([](View& v) {
        v.packPrograms.clear();
        v.packTitle.clear();
    });
}

void CloudSession::ClearInstallMessage()
{
    Update([](View& v) {
        v.installMessage.clear();
        v.installFailed = false;
    });
}

std::optional<std::pair<std::string, std::string>> CloudSession::TakeLoad()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto r = std::move(m_load);
    m_load.reset();
    return r;
}

} // namespace scp
