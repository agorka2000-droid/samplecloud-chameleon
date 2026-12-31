#pragma once
// EditorUi: the Dear ImGui content of Chameleon's window - the top bar, the preset browser and the
// settings page. The platform EditorWindow owns the ImGui context and makes it current before
// calling in.

#include "cloud_session.h"
#include "product_match.h"
#include "settings.h"
#include "wrapped_text.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct ImFont;

namespace scc
{

class ChameleonPlugin;

class EditorUi
{
public:
    EditorUi(ChameleonPlugin& plugin, void* nativeWindow);
    ~EditorUi();
    EditorUi(const EditorUi&) = delete;
    EditorUi& operator=(const EditorUi&) = delete;

    /// (Re)builds fonts and style for a DPI scale. Call with the context current, before a frame.
    void SetupFontsAndStyle(float scale, float rasterizerDensity = 1.0f);
    /// One ImGui frame (between NewFrame and Render).
    void Frame();
    /// Actions that may run a native modal loop (file dialogs) or change the window layout. Call
    /// after the frame was rendered, never inside it.
    void RunDeferredActions();
    /// A preset file dropped onto the window (UTF-8).
    void OnFileDropped(const std::string& utf8Path);
    bool TakeTextureDirty() { return false; }
    /// A popup (the synth menu, a dialog) is open. Over the synth's own editor, where only the bar
    /// is ours, the window then takes the whole area so that the popup fits.
    bool WantsOverlay() const { return m_wantsOverlay; }

private:
    enum class Page
    {
        Browser,
        Settings,
        Upload, ///< the hosted synth's current sound to the user's sample.cloud profile
        Patterns,  ///< the pattern library: loops through the synth, and out into the DAW
        GetSynths, ///< synths with presets on sample.cloud, to install or to get from their sites
    };
    /// The sections of the Settings page, in its sidebar.
    enum class SettingsSection
    {
        Plugins,
        Folders,
        Presets,
        Ai,
        Account,
    };

    void ApplyThemeColors();
    void DrawBar(const CloudSession::View& v, float height);
    /// The MCP server's badge at the cursor: gray waiting, green a client lately, red a refused
    /// request, crossed out when it is not running. Width it takes, or 0 when the server is off.
    float McpBadgeWidth() const;
    void DrawMcpBadge(float barHeight);
    void DrawPluginMenu();
    /// Loads a synth without a preset and lists its presets (when sample.cloud has some).
    void LoadSynth(const host::PluginDesc& d);
    void DrawBrowser(const CloudSession::View& v);
    void DrawSidebar(const CloudSession::View& v, float width);
    void DrawSynths(const CloudSession::View& v, int64_t all, const host::PluginDesc* bare);
    /// A framed list with its own scroll (then ImGui::EndChild).
    void BeginList(const char* id, const ImVec2& size);
    ImVec2 ListPadding() const;
    void DrawCategories(const CloudSession::View& v);
    void DrawTags(const CloudSession::View& v);
    /// The heading of the synths, which folds and unfolds the list; folded, it names the picked one.
    void DrawSynthsHeading(const std::string& picked, int64_t count);
    /// A row of the sidebar's lists: the name and how many presets it has (-1: not shown); struck: its presets are left out.
    bool FilterRow(const char* id, const std::string& name, int64_t count, bool selected, bool lit = false, bool struck = false, const char* tip = nullptr);
    bool m_synthsFolded = false; ///< Settings::synthsFolded
    std::string m_synthInView; ///< the picked synth the list was scrolled to
    std::vector<std::string> m_hoveredTags; ///< of the preset under the mouse, lit in the tag list
    int m_devHover = -1;
    bool m_rowHovered = false; ///< the mouse is over the last FilterRow
    bool m_rowRightClicked = false; ///< the last FilterRow, by the right button
    void DrawResults(const CloudSession::View& v);
    /// The loaded synth, when sample.cloud has no presets for it; else null.
    const host::PluginDesc* HostedWithoutPresets() const;
    /// In place of the preset list, while that synth is picked in the list.
    void DrawNoPresets(const host::PluginDesc& d);
    /// The sign-in prompt; why: what signing in is for ("apply presets").
    void DrawAccount(const CloudSession::View& v, const char* why = "apply presets");
    void DrawStatus(const CloudSession::View& v);
    void DrawTerms(const CloudSession::View& v);
    void DrawSettings(const CloudSession::View& v);
    void DrawSettingsPlugins();
    void DrawSettingsFolders(Settings& s, bool& changed);
    void DrawSettingsPresets(Settings& s, bool& changed);
    void DrawSettingsAi(Settings& s, bool& mcpChanged);
    void DrawSettingsAccount(const CloudSession::View& v);
    /// A section's title and the line under it that says what it is for.
    void SettingsHeading(const char* title, const char* about);
    /// A label in the left column of a settings form; the control goes after it on the same line.
    void FormLabel(const char* label);
    void DrawUpload(const CloudSession::View& v);
    void DrawUploadForm(const CloudSession::View& v);
    /// The sequence the preview plays: picked in the form, else the updated preset's, else the category's
    /// last one; null: the category's phrase.
    const UploadSequence* PreviewSequence(const UploadConfig& c, const MyPreset* update) const;
    /// The form's Preview row: what it plays, and Listen.
    void DrawPreviewChoice(const CloudSession::View& v, const MyPreset* update);
    /// The user's preset the form may update: the one an assistant named, else the one loaded; null when there is none.
    const MyPreset* UpdateCandidate(const CloudSession::View& v) const;
    void DrawUploadTarget(const CloudSession::View& v); ///< Update "X" or Upload as new
    void FillFromPreset(const MyPreset& p);
    void FillFromSynth();
    void DrawDeletePreset(const CloudSession::View& v); ///< the dialog of the row menu's Delete...
    void DrawOwnTags(const CloudSession::View& v);      ///< the dialog with the user's own tags of a preset (m_tagAsk)
    bool CanTag(const CloudSession::View& v) const;
    void AskTags(const CloudSession::View& v, const std::string& assetId, const std::string& title);
    void DrawUploadDone(const CloudSession::View& v);
    void RestoreUploadDraft(); ///< the form from the plugin's draft (a project's, or one left by another editor window)
    void SaveUploadDraft(const UploadConfig& c); ///< the form into the plugin's draft, saved with the project
    void DrawUploadProgress(const CloudSession::View& v, bool preparing);
    void OpenUpload(bool fresh = false); ///< fresh: a new form even if one is open for this sound
    /// Opens the Upload page with what an assistant filled in over MCP (ChameleonPlugin::FillUploadForm).
    void ApplyUploadFill(const UploadFormFill& fill);
    void SubmitUpload(const CloudSession::View& v);
    void DrawNothingInstalled(const CloudSession::View& v);
    void OpenGetSynths();
    void OpenPatterns();
    void DrawPatterns(const CloudSession::View& v);
    void DrawPatternFilters(const CloudSession::View& v);
    void DrawPatternList(const CloudSession::View& v, float height);
    /// The picked pattern under the list: play, its notes, tempo, key and roll, and out to the DAW.
    void DrawPatternStrip(float height);
    float PatternStripHeight() const;
    bool PatternStripNarrow() const;
    /// A click on a row: plays it, or stops it when it is the one that plays.
    void PickPattern(const std::shared_ptr<const Pattern>& p);
    void TogglePattern();
    /// Out of the window as a .mid in the key and tempo it plays with.
    void DragPattern(const std::shared_ptr<const Pattern>& p);
    void UpdatePatterns(const CloudSession::View& v);
    /// The user's own, made of the upload config's sequences.
    const std::vector<std::shared_ptr<const Pattern>>& OwnPatterns(const CloudSession::View& v);
    std::string PlayedKey(const Pattern& p) const;
    void DrawGetSynths(const CloudSession::View& v);
    void DrawGetSynth(const PluginProduct& p, bool installed); ///< one card of that page
    /// While an author's installer is open: scans now and then, until its synth is found.
    void WatchInstallers();
    std::chrono::steady_clock::time_point m_installerScan{};

    void UpdateInstalled(const CloudSession::View& v);
    void UpdateSearch(const CloudSession::View& v);
    void AutoGet(const CloudSession::View& v);
    void AutoApply();
    void GetPreset(const samplecloud::Asset& a);
    void StepPreset(const CloudSession::View& v, int dir);
    void Later(std::function<void()> f) { m_actions.push_back(std::move(f)); }

    /// The wait before a Retry button for a failed request turns on: 5 s after the first failure,
    /// twice that after each further one in a row (at most 30 s), so nobody hammers a server that
    /// is down. A request that goes through resets it.
    struct RetryWait
    {
        bool failed = false;  ///< the error was on screen in the last frame
        bool pending = false; ///< Retry was clicked: its failure is counted already
        int failures = 0;     ///< in a row
        std::chrono::steady_clock::time_point since{};
    };
    /// Every frame: failed = a retryable error is on screen, busy = the request is running.
    static void TrackRetry(RetryWait& w, bool failed, bool busy);
    /// "Retry in N s" (disabled) while waiting, then "Retry"; true when clicked.
    bool RetryButton(const char* id, RetryWait& w, bool small = true);
    /// A like, dislike or heart icon the size of a text line, lit when on; true when clicked.
    bool MarkButton(const char* id, int icon, bool on, const char* tip);
    /// The like, dislike and heart buttons of the loaded preset.
    void DrawMarks(const CloudSession::View& v, const std::string& assetId);
    float MarksWidth() const;
    /// A row's reminder of the user's own like or dislike and heart (not buttons).
    void DrawRowMarks(const CloudSession::View& v, const std::string& assetId);
    /// A failure in a tinted panel: a title, the message and, with retry, a Retry button.
    /// True when Retry was clicked.
    bool ErrorNotice(const char* id, const char* title, const std::string& message, RetryWait* retry);

    ChameleonPlugin& m_plugin;
    void* m_nativeWindow;
    float m_scale = 1.0f;
    ImFont* m_fontRegular = nullptr;
    ImFont* m_fontSmall = nullptr;
    ImFont* m_fontTitle = nullptr;
    ImFont* m_fontLabel = nullptr;

    // the level meter inside the "Chameleon" title (DrawTitleMeter): in silence the plain title; with
    // sound the letters go dark and fill with the output level (upper half left, lower half right),
    // green, then yellow, then red; the whole word turns red when it clips
    void DrawTitleMeter();
    float m_meter[2] = {};      ///< 0..1 on the dB scale, with the release applied
    float m_meterHold[2] = {};  ///< the peak hold, 0..1
    float m_holdAge[2] = {};    ///< seconds since the hold rose
    float m_clipAge = 1e9f;     ///< seconds since the output last clipped
    float m_meterActive = 0.0f; ///< 0: silence (the plain light title), 1: sound (dark letters, filled)
    float m_devMeter = -1.0f;   ///< SCC_EDITOR_METER: a fixed linear peak for screenshots
    int m_devSelect = -1;       ///< SCC_EDITOR_SELECT: this result shows as the loaded preset
    int m_devRowMenu = -1;      ///< SCC_EDITOR_ROW_MENU: this result's right-click menu opens once
    bool m_devUploadDone = false; ///< SCC_EDITOR_UPLOAD_DONE: the Upload page shows a made-up finished upload
    int m_devDelete = -1; ///< SCC_EDITOR_DELETE=<n>: the n-th result's Delete dialog, open
    std::string m_devUploadStage; ///< SCC_EDITOR_UPLOAD_STAGE: ... or a made-up upload at this stage
    const void* m_appliedTheme = nullptr;

    Page m_page = Page::Browser;
    std::vector<std::function<void()>> m_actions;

    // what is installed and has presets
    std::vector<InstalledProduct> m_installed; ///< with presets on sample.cloud: what the browser lists
    std::set<std::string> m_installedSlugs;    ///< these and the ones without presets (the Get synths page)
    uint64_t m_registryGeneration = ~uint64_t(0);
    uint64_t m_productsSeen = ~uint64_t(0);
    uint64_t m_catalogSeen = 0; ///< CloudSession::View::catalogVersion of the last search
    bool m_productsRequested = false;

    // search
    char m_query[256] = {};
    char m_synthQuery[64] = {}; ///< the filter in the synth menu
    std::string m_productFilter; ///< a product slug; empty = every installed one
    bool m_heartedOnly = false;  ///< the presets list shows only the hearted ones
    bool m_hostedOnly = false;   ///< the loaded synth is picked in the list, and sample.cloud has no presets for it
    bool m_synthLoading = false; ///< LoadSynth queued a load that has not run yet
    std::string m_productWanted; ///< the project's synth filter (or SCC_EDITOR_SYNTH), applied once that product is installed and matched
    void RestoreFilters(); ///< from the project, when the window opens
    void KeepFilters();    ///< for the project and the next window
    bool m_tableMade = false; ///< the results table took over the restored sort
    std::string m_devLoad;          ///< SCC_EDITOR_LOAD: part of a synth's name (lowercase), loaded once found
    bool m_wantsOverlay = false;
    // only the bar shows, over the synth's editor: its tooltips would cover the synth
    bool m_barOnly = false;
    bool TipHovered(int hoveredFlags = 0) const;
    bool m_devOpenMenu = false;     ///< SCC_EDITOR_MENU: the synth menu opens on the first frame
    std::string m_category;      ///< empty = any
    std::string m_author;        ///< the presets by this author (PresetAuthor); empty = any
    std::vector<std::string> m_tags; ///< presets with all of these tags
    std::vector<std::string> m_notTags; ///< and with none of these: struck out in the filters
    /// A click on a tag: into the filter or out of it; exclude (Alt or the right button): its presets are left out.
    void PickTag(const std::string& tag, bool exclude);
    /// The filters in use as chips at the top of the sidebar (author, category, tags); a click
    /// takes one off.
    void DrawFilterChips(float width);
    PresetSort m_sort = PresetSort::Default; ///< picked by a click on a column's header
    bool m_sortDescending = false;
    CloudSession::SearchFilters m_searched;
    bool m_searchedOnce = false;
    std::chrono::steady_clock::time_point m_queryChanged{};
    bool m_queryDirty = false;
    bool m_autoGetDone = false;
    std::chrono::steady_clock::time_point m_autoApplyAt{}; ///< unset until the first frame
    bool m_autoApplyDone = false;
    RetryWait m_searchRetry, m_productsRetry, m_installRetry, m_uploadConfigRetry, m_uploadRetry;

    // Page::Patterns
    PatternFilters m_patternFilters;
    PatternFilters m_patternsSearched;
    bool m_patternsSearchedOnce = false;
    bool m_patternsToTop = false; ///< a new list was asked for: it is shown from its start
    char m_patternQuery[128] = {};
    bool m_patternQueryDirty = false;
    std::chrono::steady_clock::time_point m_patternQueryChanged{};
    std::shared_ptr<const std::vector<UploadSequence>> m_ownPatternsFrom; ///< what m_ownPatterns was made of
    std::vector<std::shared_ptr<const Pattern>> m_ownPatterns;
    std::string m_patternError; ///< why it does not play or could not be dragged
    std::chrono::steady_clock::time_point m_patternSince{}; ///< when Play was pressed
    bool m_draggingOut = false;
    std::shared_ptr<int> m_alive = std::make_shared<int>(0); ///< a drag can end after the window closed
    int m_devPattern = -1; ///< SCC_EDITOR_PATTERN
    bool m_devDrag = false; ///< SCC_EDITOR_DRAG
    RetryWait m_patternsRetry;

    /// The upload form (Page::Upload).
    struct UploadForm
    {
        char title[128] = {};
        char description[2048] = {};
        char tags[256] = {};
        char author[96] = {};
        int category = -1; ///< index into UploadConfig::categories; -1: not chosen
        std::optional<std::string> sequence; ///< picked for the preview of this sound: an UploadSequence's id; "": the category's phrase
        int license = 0;
        std::string licenseWanted; ///< a slug an assistant gave (fill_upload_form), picked once the licenses load
        bool makePublic = false;
        bool rights = false;
        bool authorFilled = false; ///< author[] got the suggestion from the config
        bool edited = false; ///< the user typed or chose something since it was opened
        std::string updateId;       ///< the user's preset this sound replaces; empty: a new preset
        bool updateGiven = false;   ///< an assistant named it (or a saved draft did): it need not be the one loaded
        bool targetDecided = false; ///< Update or Upload as new was picked, by the form or by the user
        std::string error;
        std::string openedFor; ///< the synth and patch the form was opened for: back on the page, the form stays
        // what the synth's own state says about the patch (patch_info.h), read when the form opens
        bool titleFromSynth = false;  ///< title[] is the patch name the synth reports
        std::string patchAuthor;      ///< the patch's author as the synth has it
        std::vector<std::string> categoryHints; ///< the synth's category word, then the preset's folder;
                                                ///< the first that names one of ours picks it once they load
    };
    UploadForm m_upload;
    /// What the preview plays after each category's last upload: an UploadSequence's id, or "" (its phrase).
    std::map<std::string, std::string> m_sequenceFor;
    bool m_sequencesMayChange = false; ///< the user went to write one on sample.cloud: the list loads again when it opens
    std::string m_listenError;
    std::chrono::steady_clock::time_point m_listenSince{};
    std::unique_ptr<UploadForm> m_uploadBefore; ///< typed into and never uploaded when the form started again: offered back
    WrappedText m_descriptionWrap;
    struct TagAsk
    {
        std::string id, title;
    };
    std::optional<TagAsk> m_tagAsk; ///< the preset whose own tags are open
    char m_newTag[64] = "";
    std::string m_tagsTyped; ///< what the list of existing tags was last narrowed by
    struct DeleteAsk
    {
        std::string id, title, synth; ///< the synth: many presets share a title ("Init")
        bool isPublic = false;
        uint64_t deletedBefore = 0; ///< View::deleted when it was asked: the dialog closes when it goes up
    };
    std::optional<DeleteAsk> m_deleteAsk; ///< the row menu's Delete..., until answered
    uint64_t m_draftLoadsSeen = ~uint64_t(0); ///< ChameleonPlugin::UploadDraftLoads the form was restored for

    std::string m_settingsError;
    SettingsSection m_settingsSection = SettingsSection::Plugins;
    char m_pluginQuery[128] = {}; ///< the filter above the list of plugins found
    int m_mcpPortEdit = 0; ///< the MCP port field while it is edited (0: not yet read)
};

} // namespace scc
