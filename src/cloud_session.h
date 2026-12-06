#pragma once
// CloudSession: the sample.cloud side of one Chameleon instance. Sign-in, the list of plugin
// products, the preset search and preset downloads run on background threads; the editor reads a
// snapshot (View) under a lock. A downloaded preset is handed to the plugin through
// requestMainThread + TakeLoad() on the main thread.
//
// All instances in a process share one samplecloud::Client. Chameleon uses the OAuth client and the
// credential store of SampleCloud Player, so signing in to one signs in to both.

#include <samplecloud/samplecloud.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace scc
{

/// One background thread for one kind of job; a new job replaces one that has not started yet.
class LatestJobThread
{
public:
    LatestJobThread() = default;
    ~LatestJobThread() { Stop(); }
    LatestJobThread(const LatestJobThread&) = delete;
    LatestJobThread& operator=(const LatestJobThread&) = delete;

    void Post(std::function<void()> job);
    void Stop();

private:
    void Run();

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::function<void()> m_pending;
    bool m_quit = false;
    std::thread m_thread;
};

/// A synth the catalog has presets for (GET /v1/plugin-products).
struct PluginProduct
{
    std::string id, slug, name, vendor, website;
    std::vector<std::string> presetFormats;
    std::vector<std::string> clapIds, vst3ClassIds, vst2Ids;
    int64_t presetCount = -1;
};

/// Parses GET /v1/plugin-products (data[]) and the singular-key form older servers stored.
std::vector<PluginProduct> ParsePluginProducts(const nlohmann::json& j);

class CloudSession
{
public:
    enum class Account
    {
        Checking,
        SignedOut,
        SigningIn,
        SignedIn,
    };

    struct SearchFilters
    {
        std::string q;
        std::vector<std::string> plugins; ///< product slugs (the installed ones); empty = no search
        std::string category;             ///< preset category ("Leads"); empty = any
        bool operator==(const SearchFilters& o) const { return q == o.q && plugins == o.plugins && category == o.category; }
        bool operator!=(const SearchFilters& o) const { return !(*this == o); }
    };

    /// A preset to apply, from a download (TakeLoad).
    struct PresetFile
    {
        std::string path; ///< UTF-8
        std::string assetId;
        std::string title;
        std::string productSlug;
    };

    struct View
    {
        Account account = Account::Checking;
        std::string userName;
        std::string userCode;
        std::string verificationUrl;
        std::string accountMessage;

        // plugin products
        bool productsLoading = false;
        bool productsLoaded = false;
        std::vector<PluginProduct> products;
        std::string productsError;
        bool productsRetryable = false; ///< productsError may pass on its own (network, 5xx, 429)

        // preset search
        SearchFilters filters;
        bool searching = false;
        bool searched = false;
        std::vector<samplecloud::Asset> results;
        bool hasMore = false;
        std::string nextCursor;
        int64_t total = -1;
        std::map<std::string, int64_t> pluginCounts;   ///< presets per product slug (without the category filter)
        std::map<std::string, int64_t> categoryCounts; ///< presets per category (without the category filter)
        std::string searchError;
        bool searchRetryable = false;
        bool searchErrorMore = false; ///< the failed request was "show more", not a new search

        // download
        bool installing = false;
        std::string installTitle;
        samplecloud::DownloadProgress progress;
        std::string installMessage;
        bool installFailed = false;
        bool installRetryable = false; ///< RetryInstall may help

        bool termsNeeded = false;
        std::string termsUrl;
        std::string termsAssetId, termsTitle, termsProduct;
    };

    explicit CloudSession(std::function<void()> requestMainThread);
    ~CloudSession();
    CloudSession(const CloudSession&) = delete;
    CloudSession& operator=(const CloudSession&) = delete;

    template <class F>
    void Read(F&& f)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        f(static_cast<const View&>(m_view));
    }

    void SignIn();
    void CancelSignIn();
    void SignOut();
    /// The plugin products: from the cache on disk at once, then fresh from sample.cloud.
    void LoadProducts();
    void Search(const SearchFilters& filters, bool more);
    /// Gets the preset into the user's library, downloads it and hands it over (TakeLoad).
    void GetPreset(const std::string& assetId, const std::string& title, const std::string& productSlug, bool acceptTerms = false);
    void AcceptTerms();
    void DeclineTerms();
    void CancelInstall();
    void ClearInstallMessage();
    /// GetPreset again with what the last one asked for (after installFailed).
    void RetryInstall();

    /// Main thread: a downloaded preset to apply.
    std::optional<PresetFile> TakeLoad();

    static std::string AssetPageUrl(const std::string& assetId);
    /// Where Chameleon keeps its own files (plugin list, caches).
    static std::string DataFolder();

private:
    void CheckAccount();
    void Update(const std::function<void(View&)>& f);
    void HandleSignedOutError(const samplecloud::Error& e);
    void RunGet(std::string assetId, std::string title, std::string productSlug, bool acceptTerms);

    std::shared_ptr<samplecloud::Client> m_client;
    std::function<void()> m_requestMainThread;

    std::mutex m_mutex;
    View m_view;
    std::optional<PresetFile> m_load;
    struct GetRequest
    {
        std::string assetId, title, productSlug;
        bool acceptTerms = false;
    };
    std::optional<GetRequest> m_lastGet; ///< under m_mutex

    std::atomic<bool> m_cancelSignIn{false};
    std::atomic<bool> m_cancelInstall{false};
    std::atomic<bool> m_legacyServer{false}; ///< the server predates GET /v1/plugin-products and plugin=a,b

    // Last members: destroyed (stopped and joined) first.
    LatestJobThread m_accountJobs, m_productJobs, m_searchJobs, m_installJobs;
};

} // namespace scc
