#pragma once
// CloudSession: the sample.cloud side of one plugin instance. Sign-in, catalog search, the user's
// library and downloads run on background threads; the editor reads a snapshot (View) under a lock
// and calls the methods below. A downloaded program is handed to the plugin through
// requestMainThread + TakeLoad() on the main thread.
//
// All instances in a process share one samplecloud::Client (and the OS credential store), so
// signing in once signs in every instance and every plugin format.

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

namespace scp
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

    /// What the catalog search asks for. Values are taxonomy values ("drums/kick",
    /// "character:bright", "ambient"); empty = any.
    struct SearchFilters
    {
        std::string q;
        std::string instrument;
        std::string character;
        std::string genre;
        bool operator==(const SearchFilters& o) const
        {
            return q == o.q && instrument == o.instrument && character == o.character && genre == o.genre;
        }
        bool operator!=(const SearchFilters& o) const { return !(*this == o); }
    };

    /// A filter term, in tree order (subterms follow their parent, one level deeper).
    struct Term
    {
        std::string value;
        std::string label;
        int depth = 0;
    };

    struct ProgramChoice
    {
        std::string path; ///< UTF-8
        std::string name;
        std::string assetId;
    };

    /// What the editor shows. Read it only inside Read().
    struct View
    {
        Account account = Account::Checking;
        std::string userName;
        std::string userCode;        ///< while signing in
        std::string verificationUrl; ///< while signing in, with the code filled in
        std::string accountMessage;  ///< last sign-in problem

        // catalog search
        SearchFilters filters; ///< of the search shown (or running)
        std::vector<Term> instrumentTerms, characterTerms, genreTerms; ///< empty until loaded
        /// Programs per instrument term for the search without its instrument filter, like the
        /// web keyboard's tree; allCount: all of them. Empty / -1 until counted.
        std::map<std::string, int64_t> instrumentCounts;
        int64_t allCount = -1;
        bool searching = false;
        bool searched = false;
        std::vector<samplecloud::Asset> results;
        bool hasMore = false;
        std::string nextCursor;
        int64_t total = -1;
        std::string searchError;

        // the user's library
        bool libraryLoading = false;
        bool libraryLoaded = false;
        std::vector<samplecloud::LibraryItem> library;
        std::string libraryError;

        // get + download
        bool installing = false;
        std::string installTitle;
        samplecloud::DownloadProgress progress;
        std::string installMessage;
        bool installFailed = false;

        // terms the user has to accept before the first download
        bool termsNeeded = false;
        std::string termsUrl;
        samplecloud::Target termsTarget;
        std::string termsTitle;

        // programs of a downloaded pack, for the user to pick one
        std::string packTitle;
        std::vector<ProgramChoice> packPrograms;

        // what sample.cloud says about the loaded program (author, links, license, size)
        std::string infoAssetId;
        std::optional<samplecloud::Asset> info;
        bool infoLoading = false;
        /// Its cover (its own or its pack's) as a JPEG in the cache, once there; empty if it has none.
        std::string infoArtPath;
        /// The cover's main color (0xRRGGBB), -1 if unknown.
        int64_t infoArtColor = -1;
    };

    /// requestMainThread: asks the host for a main-thread callback (clap_host::request_callback);
    /// called from worker threads.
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
    void Search(const SearchFilters& filters, bool more);
    void LoadLibrary();
    /// Gets the program (or pack) into the user's library, downloads it and loads it.
    void Get(const samplecloud::Target& target, const std::string& title, bool acceptTerms = false);
    void AcceptTerms();
    void DeclineTerms();
    void CancelInstall();
    void ClearPackPrograms();
    void ClearInstallMessage();
    /// Gets the catalog entry of a program into View::info: from the cache on disk at once, then
    /// fresh from sample.cloud. Cheap to call every frame with the same id.
    void LoadAssetInfo(const std::string& assetId);

    /// Main thread: a downloaded program to load, as {path, assetId}.
    std::optional<std::pair<std::string, std::string>> TakeLoad();

    static std::string AssetPageUrl(const std::string& assetId);
    static std::string LibraryRoot();

private:
    void CheckAccount();
    void Update(const std::function<void(View&)>& f);
    void HandleSignedOutError(const samplecloud::Error& e);
    void RunGet(samplecloud::Target target, std::string title, bool acceptTerms);

    std::shared_ptr<samplecloud::Client> m_client;
    std::function<void()> m_requestMainThread;

    std::mutex m_mutex;
    View m_view;
    std::optional<std::pair<std::string, std::string>> m_load;

    std::atomic<bool> m_cancelSignIn{false};
    std::atomic<bool> m_cancelInstall{false};

    // Last members: destroyed (stopped and joined) first.
    LatestJobThread m_accountJobs, m_searchJobs, m_libraryJobs, m_installJobs, m_infoJobs;
};

} // namespace scp
