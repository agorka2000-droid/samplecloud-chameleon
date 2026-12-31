#pragma once
// CloudSession: the sample.cloud side of one Chameleon instance. Sign-in, the list of plugin
// products, the preset search and preset downloads run on background threads; the editor reads a
// snapshot (View) under a lock. A downloaded preset is handed to the plugin through
// requestMainThread + TakeLoad() on the main thread.
//
// All instances in a process share one samplecloud::Client. Chameleon uses the OAuth client and the
// credential store of SampleCloud Player, so signing in to one signs in to both.

#include "chameleon_state.h"
#include "phrase_book.h"
#include "synth_build.h"

#include <samplecloud/samplecloud.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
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
    std::string id, slug, name, vendor, website, tagline;
    std::vector<std::string> presetFormats;
    std::vector<std::string> clapIds, vst3ClassIds, vst2Ids;
    int64_t presetCount = -1;
    std::optional<SynthBuild> install; ///< the build for this system Chameleon can install by itself
};

/// Parses GET /v1/plugin-products (data[]) and the singular-key form older servers stored.
std::vector<PluginProduct> ParsePluginProducts(const nlohmann::json& j);
/// A preset's author as the browser shows it and the author filter matches it: the synth's author
/// field (preset.author), else the asset's author.
std::string PresetAuthor(const samplecloud::Asset& a);

/// The column the presets are ordered by. Default: by title, or the best matches first when words are searched.
enum class PresetSort
{
    Default,
    Title,
    Synth,
    Category,
    Author
};
/// Orders presets as the server does: by the column, then by synth and title, so that the presets of
/// one synth stay together; presets without a value come last in both directions.
void SortPresets(std::vector<samplecloud::Asset>& items, PresetSort by, bool descending);

/// A render the server wants made for each uploaded preset (upload-config "renders"): its name, and a
/// phrase at root, or "category": the chosen category's phrase and root. RendersToMake fills in the
/// notes to play (phrase_book.h) and the longest tail. tempo: what the synth hears from the
/// transport, 120 unless the server asks for another ("tempo_renders").
struct UploadRender
{
    std::string name, phrase;
    int root = 48;
    std::vector<host::Note> notes;
    double tailMax = 2.0;
    double tempo = 120.0;
    std::string sequence; ///< the preview only: the UploadSequence it plays instead of a phrase
};

/// A note sequence a preview can play instead of its category's phrase (upload-config "sequences"):
/// one the user wrote on sample.cloud, or a built-in one.
struct UploadSequence
{
    std::string id, name;
    std::string category; ///< the heading a built-in one stands under ("Bass"); empty: the user's own
    double tempo = 120.0;
    double seconds = 0.0; ///< when its last note ends
    std::vector<host::Note> notes;
};

/// A genre of sample.cloud, to filter patterns by.
struct PatternGenre
{
    std::string id, label; ///< "hip-hop/trap", "Trap"
    int depth = 0;         ///< 1: under the last one of depth 0
};

/// What the preset upload form offers (GET /v1/me/presets/upload-config).
struct UploadConfig
{
    std::string authorName;  ///< the credit set in the account; empty: not set, the form asks once
    std::string accountName; ///< suggested for the first credit
    bool emailVerified = false;
    bool updates = false; ///< the server takes a new sound for a preset of the user's (asset_id); an older one would make a second preset
    std::string profileUrl, accountUrl;
    struct Category
    {
        std::string name, phrase; ///< phrase: what the preview plays (a phrase of UploadConfig::phrases)
        int root = 48;
    };
    std::vector<Category> categories;
    struct License
    {
        std::string slug, title, summary, url;
    };
    std::vector<License> licenses;
    int64_t quotaBytes = 0, usedBytes = 0;
    int64_t uploadsPerDay = 0, uploadsToday = 0;
    int64_t titleChars = 100, descriptionChars = 2000, maxTags = 10;
    int64_t previewBytes = 0; ///< the most a preview (or another render) may have; 0: not said
    /// What the server wants rendered for each preset; rendersGiven false: an older server, only the preview.
    using Render = UploadRender;
    std::vector<Render> renders;
    bool rendersGiven = false;
    /// The notes of the phrases ("phrases", "tail_max_s"); empty from an older server: Chameleon's own.
    PhraseBook phrases;
    double previewSeconds = 15.0; ///< the longest preview the server takes
    /// The user's own sequences, then the built-in ones; none from an older server. Shared: the view
    /// is copied for every frame.
    std::shared_ptr<const std::vector<UploadSequence>> sequences = std::make_shared<std::vector<UploadSequence>>();
    std::string sequencesUrl; ///< the page where the user writes them
    /// The sequence of that id; null when there is none, or it is too long for a preview.
    const UploadSequence* Sequence(const std::string& id) const;
    /// Whether a preview of it stays within previewSeconds, with some of the release.
    bool Fits(const UploadSequence& s) const;
};

/// Parses GET /v1/me/presets/upload-config (src/upload_plan.cpp).
UploadConfig ParseUploadConfig(const nlohmann::json& j);

/// A preset the user uploaded, as GET /v1/me/presets gives it: what they may update or delete.
struct MyPreset
{
    std::string id, title, description, category, license, productSlug;
    std::string status;       ///< "private", "published" or "rejected" (taken down by a moderator)
    std::string presetFormat; ///< "vstpreset" or "clap-preset"
    std::vector<std::string> tags;
    std::string previewSequence; ///< the UploadSequence its preview plays; empty: the category's phrase
    int revision = 0; ///< 0: an older server, which cannot update it
    bool IsPublic() const { return status == "published"; }
};

/// Parses the list of GET /v1/me/presets, by id (src/upload_plan.cpp).
std::map<std::string, MyPreset> ParseMyPresets(const nlohmann::json& j);

/// Whether the sound of a synth hosted in this format ("clap" or "vst3") may replace the preset's:
/// the server knows how, the preset was not taken down and its file is of the same format.
bool CanUpdatePreset(const UploadConfig& c, const MyPreset& p, const std::string& pluginFormat);

/// One preset for UploadPreset: the file, its preview and what the user filled in.
struct PresetUpload
{
    std::vector<uint8_t> preset;
    std::string filename;            ///< with the extension of its format (.vstpreset, .clap-preset)
    std::vector<uint8_t> previewWav; ///< empty: none (the preset made no sound)
    std::string pluginFormat;        ///< "clap" or "vst3"
    std::string pluginId, pluginName, pluginVendor, pluginVersion;
    std::string title, description, category, license;
    std::vector<std::string> tags;
    std::string phrase; ///< what the preview played
    int root = 48;
    std::string sequence; ///< the UploadSequence it played instead of a phrase
    bool makePublic = false;
    std::string assetId;  ///< the user's preset this sound replaces; empty: a new preset
    int baseRevision = 0; ///< the revision of it the user saw: refused if sample.cloud is past it
    std::string setAuthorName; ///< non-empty: the first credit, saved to the account before the upload
    /// The other renders the server asked for (upload-config "renders"), each a WAV like the preview.
    struct Render
    {
        std::string name, phrase;
        int root = 48;
        std::vector<uint8_t> wav;
    };
    std::vector<Render> renders;
    std::string key; ///< the Idempotency-Key: the same on a retry, so that one upload makes one preset
};

/// Fields an assistant wrote into the upload form over MCP (fill_upload_form); unset ones keep what
/// the form starts with for the current sound.
struct UploadFormFill
{
    std::optional<std::string> title, description;
    std::string category, license, author; ///< empty: not given (category and license as sample.cloud names them)
    std::optional<std::vector<std::string>> tags;
    std::optional<bool> makePublic;
    std::string updateId; ///< the user's preset the sound is to replace; empty: a new preset
};

/// The renders to make for an upload in the category whose preview plays categoryPhrase at
/// categoryRoot: "preview" first, then every other render of the config whose phrase Chameleon
/// knows ("category" = the category's), each name once. Without "renders" in the config: the preview.
/// sequence: what the preview plays instead of the phrase (null: the phrase).
std::vector<UploadConfig::Render> RendersToMake(const UploadConfig& config, const std::string& categoryPhrase, int categoryRoot,
                                                const UploadSequence* sequence = nullptr);

/// The category a hint names, the first hint that names one winning: the synth's own category or the
/// preset file's folder, matched loosely ("Bass" / "Basses", "Lead" / "Leads"). Its index, or -1.
int CategoryFromHints(const UploadConfig& config, const std::vector<std::string>& hints);

/// Tags as an upload sends them: trimmed, lower case, at most 40 characters, no repeats, at most
/// maxTags (none when maxTags <= 0).
std::vector<std::string> CleanTags(const std::vector<std::string>& tags, int64_t maxTags);

/// The body of POST /v1/me/presets/uploads.
nlohmann::json UploadRequestBody(const PresetUpload& u);

/// The bytes for a file of that answer's "files": role "preset", "preview" or a render's name;
/// null for a role Chameleon did not make.
const std::vector<uint8_t>* UploadFileBytes(const PresetUpload& u, const std::string& role);

class CloudSession
{
public:
    /// A tag as sample.cloud keeps it: lower case, single spaces, mono and poly in full; "" for nothing.
    static std::string CleanTag(const std::string& tag);
    /// monophonic for polyphonic and the other way round, else "".
    static std::string OppositeVoice(const std::string& tag);
    /// Tags to offer for a preset: the user's recent ones, polyphonic and monophonic, then the most used.
    /// typed (clean) keeps those that contain it.
    static std::vector<std::string> SuggestTags(const std::vector<std::string>& recent, const std::map<std::string, int64_t>& counts, const std::vector<std::string>& pub,
                                                const std::vector<std::string>& own, const std::string& typed, size_t most);
    /// The user's own tags of a preset after a change: what is added takes the place of its opposite.
    static std::vector<std::string> WithTagChanges(std::vector<std::string> own, const std::vector<std::string>& add, const std::vector<std::string>& remove);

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
        std::vector<std::string> plugins; ///< product slugs (the installed ones, or the picked one); empty = no search
        std::vector<std::string> installed; ///< what the counts per synth cover, whichever is picked; empty = plugins
        std::string category;             ///< preset category ("Leads"); empty = any
        std::string author;               ///< the presets by this author (PresetAuthor); empty = any
        std::vector<std::string> tags;    ///< presets with all of these tags
        std::vector<std::string> notTags; ///< and with none of these
        bool heartedOnly = false;         ///< only the presets the user hearted (favorites)
        PresetSort sort = PresetSort::Default;
        bool descending = false; ///< with a sort picked: Z to A
        bool operator==(const SearchFilters& o) const
        {
            return q == o.q && plugins == o.plugins && installed == o.installed && category == o.category && author == o.author && tags == o.tags && notTags == o.notTags &&
                   heartedOnly == o.heartedOnly && sort == o.sort && descending == o.descending;
        }
        bool operator!=(const SearchFilters& o) const { return !(*this == o); }
    };

    /// A preset to apply, from a download (TakeLoad).
    struct PresetFile
    {
        std::string path; ///< UTF-8
        std::string assetId;
        std::string title;
        std::string productSlug;
        int revision = 0; ///< of a preset of the user's own; else 0
    };

    /// What happened to the user's presets that the instance holding their sound must know (TakePresetNews).
    struct PresetNews
    {
        bool uploaded = false; ///< the sound uploaded from here is this preset now
        bool deleted = false;  ///< the preset is gone
        std::string assetId, title;
        int revision = 0;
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
        uint64_t productsVersion = 0; ///< changes each time products is set
        uint64_t catalogVersion = 0;  ///< changes when an upload adds a preset: search again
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
        std::map<std::string, int64_t> pluginCounts;   ///< presets per product slug, of every installed synth (all filters but the synth)
        bool pluginCountsKnown = false; ///< then a synth missing from pluginCounts has none
        std::map<std::string, int64_t> categoryCounts; ///< presets per category (without the category filter)
        std::map<std::string, int64_t> tagCounts;      ///< presets per tag among those found (all filters)
        bool tagCountsPartial = false; ///< an older server: only the tags of the presets loaded so far
        std::string searchError;
        bool searchRetryable = false;
        bool searchErrorMore = false; ///< the failed request was "show more", not a new search

        // patterns (LoadPatterns): the library's, or the user's own with patternFilters.mine
        PatternFilters patternFilters;
        bool patternsLoading = false;
        bool patternsLoaded = false; ///< an answer came for patternFilters
        std::shared_ptr<const std::vector<std::shared_ptr<const Pattern>>> patterns = std::make_shared<std::vector<std::shared_ptr<const Pattern>>>();
        bool patternsMore = false;
        std::string patternsCursor;
        int64_t patternsTotal = -1;
        std::string patternsError;
        bool patternsRetryable = false;
        bool patternsErrorMore = false; ///< the failed request was "show more"
        std::shared_ptr<const std::vector<PatternGenre>> patternGenres = std::make_shared<std::vector<PatternGenre>>(); ///< all there are
        std::shared_ptr<const std::set<std::string>> libraryGenres, ownGenres; ///< ids of the ones with patterns; null: not known
        bool ownPatternsLegacy = false; ///< the server has no /v1/me/patterns: the user's own are uploadConfig.sequences, notes only

        // the user's own marks on presets: hearts (favorites) and likes or dislikes (ratings)
        bool marksLoaded = false;
        std::set<std::string> hearted;     ///< asset ids
        std::map<std::string, int> votes;  ///< asset id -> 1 like, -1 dislike
        /// The user's own tags on presets, by asset id: only they see them (docs of sample.cloud: own tags).
        std::map<std::string, std::vector<std::string>> ownTags;
        std::map<std::string, int64_t> allTags; ///< presets per tag in the whole catalog, whatever is filtered (LoadAllTags)
        std::vector<std::string> recentTags; ///< tags the user gave presets, the last one first
        bool ownTagsKnown = false;         ///< loaded; stays false with a server that has none
        std::string marksError;            ///< the last mark that did not go through, or the load that failed

        // the presets the user uploaded (menu on the Presets page, Upload page)
        bool mineLoaded = false;
        std::map<std::string, MyPreset> mine; ///< by asset id
        std::string deletingId;   ///< the one being deleted
        std::string deleteError;  ///< why the last one was not
        bool deleteRetryable = false;
        uint64_t deleted = 0;     ///< how many were deleted: the dialog closes when it goes up

        // download
        bool installing = false;
        std::string installTitle;
        samplecloud::DownloadProgress progress;
        std::string installMessage;
        bool installFailed = false;
        bool installRetryable = false; ///< RetryInstall may help
        bool installNeedsSignIn = false; ///< failed for want of an account; it runs again after SignIn

        // preset upload
        bool uploadConfigLoading = false;
        bool uploadConfigLoaded = false;
        UploadConfig uploadConfig;
        std::string uploadConfigError;
        bool uploadConfigRetryable = false;
        bool uploadNeedsSignIn = false; ///< the sign-in predates uploads (no presets:write): sign in again
        bool uploading = false;
        bool uploadIsUpdate = false; ///< the one running replaces the sound of a preset that is there
        std::string uploadStage; ///< what the upload is doing now
        bool uploadDone = false;
        std::string uploadError;
        bool uploadRetryable = false;
        std::string uploadedAssetId, uploadedPageUrl;
        std::string uploadedTitle, uploadedSynth, uploadedCategory; ///< what the done page shows
        bool uploadedPublic = false;
        bool uploadedUpdate = false;  ///< it replaced the sound of a preset that was there
        int uploadedRevision = 1;
        bool uploadedPreview = false; ///< it went with a preview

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

    /// What the upload form needs (categories, licenses, the user's credit).
    void LoadUploadConfig();
    /// Signs out and in again, asking for the right to upload presets.
    void SignInForUploads();
    /// Saves the credit if asked, uploads the file and its preview and waits until sample.cloud has
    /// made the preset; the View says how it went.
    void UploadPreset(PresetUpload upload);
    /// UploadPreset again with the same preset (after uploadError).
    void RetryUpload();
    void ClearUpload();

    /// Deletes one of the user's own presets from sample.cloud; the View says how it goes.
    void DeletePreset(const std::string& assetId);
    void ClearDeleteError();
    /// Main thread: an upload that went through or a preset deleted since the last call.
    std::optional<PresetNews> TakePresetNews();

    /// Likes (1), dislikes (-1) or clears (0) the user's vote on a preset; the View shows it at once.
    void SetVote(const std::string& assetId, int vote);
    /// Hearts a preset (adds it to the user's favorites) or takes the heart off.
    void SetHeart(const std::string& assetId, bool on);
    /// Adds and takes off tags of the user's own on a preset; the View shows it at once. monophonic
    /// and polyphonic replace each other.
    void ChangeOwnTags(const std::string& assetId, const std::vector<std::string>& add, const std::vector<std::string>& remove);
    void ClearMarksError();
    /// Fills View::allTags, once: the tags to offer, so that nobody makes up another word for one of them.
    void LoadAllTags();

    /// Patterns that match the filters, of the library or the user's own; more: the next page.
    void LoadPatterns(const PatternFilters& filters, bool more);
    /// Fills View::patternGenres and libraryGenres, once.
    void LoadPatternGenres();

    /// Main thread: a downloaded preset to apply.
    std::optional<PresetFile> TakeLoad();

    static std::string AssetPageUrl(const std::string& assetId);
    /// The shared client, for one-off calls outside the editor (MCP). Its calls block.
    std::shared_ptr<samplecloud::Client> Client() const { return m_client; }
    /// An error worded as the editor shows it.
    static std::string Describe(const samplecloud::Error& e);
    /// Where Chameleon keeps its own files (plugin list, caches).
    static std::string DataFolder();

private:
    void CheckAccount();
    void Update(const std::function<void(View&)>& f);
    void HandleSignedOutError(const samplecloud::Error& e);
    void RunGet(std::string assetId, std::string title, std::string productSlug, bool acceptTerms);
    void RunUpload(PresetUpload& upload);
    /// Waits before a retry; false when the session is going away.
    bool Pause(std::chrono::milliseconds time);
    void RequestMarks();
    /// v.tagCounts from v.results.
    static void CountTags(View& v);
    void RunMarks();
    /// The user's hearts and votes from sample.cloud into the View; false with marksError set on failure.
    bool LoadMarks();
    /// The user's uploaded presets into the View; what is there stays when it fails.
    void LoadMine();
    void AddNews(PresetNews news);
    void SearchHearted(const SearchFilters& filters);
    /// Sets the user's own tags of a preset in the View, and the tag counts with them.
    static void SetOwnTags(View& v, const std::string& assetId, std::vector<std::string> own);

    std::shared_ptr<samplecloud::Client> m_client;
    std::function<void()> m_requestMainThread;

    std::mutex m_mutex;
    View m_view;
    std::optional<PresetFile> m_load;
    std::vector<PresetNews> m_news; ///< under m_mutex
    struct GetRequest
    {
        std::string assetId, title, productSlug;
        bool acceptTerms = false;
    };
    std::optional<GetRequest> m_lastGet; ///< under m_mutex
    std::shared_ptr<PresetUpload> m_lastUpload; ///< under m_mutex
    std::shared_ptr<samplecloud::HttpTransport> m_transport; ///< for the signed upload URLs

    struct MarkChange
    {
        std::optional<int> vote, prevVote;
        std::optional<bool> heart, prevHeart;
        std::vector<std::string> addTags, removeTags;
        std::optional<std::vector<std::string>> prevOwn; ///< with addTags or removeTags
    };
    std::map<std::string, MarkChange> m_markChanges; ///< under m_mutex: not sent yet
    bool m_marksWanted = false;                      ///< under m_mutex: load the marks
    std::map<std::string, samplecloud::Asset> m_heartedAssets; ///< under m_mutex: hearted presets fetched so far

    std::atomic<bool> m_quitting{false};
    std::atomic<bool> m_cancelSignIn{false};
    std::atomic<bool> m_cancelInstall{false};
    std::atomic<bool> m_legacyServer{false}; ///< the server predates GET /v1/plugin-products and plugin=a,b

    // Last members: destroyed (stopped and joined) first.
    LatestJobThread m_accountJobs, m_productJobs, m_searchJobs, m_installJobs, m_uploadJobs, m_markJobs, m_deleteJobs, m_tagJobs, m_patternJobs, m_genreJobs;
};

} // namespace scc
