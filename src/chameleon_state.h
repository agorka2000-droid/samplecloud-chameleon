#pragma once
// What Chameleon saves in a project: which plugin it hosts, which sample.cloud preset was applied
// last, and the hosted plugin's own state (opaque bytes).
//
// Layout: "SCCH", u32 version, u32 JSON size, JSON (UTF-8), u32 blob size, blob; integers little
// endian. JSON: {"plugin": {format, id, name, vendor, version, path}, "preset": {asset_id, title,
// product, path, revision}, "params": [the hosted parameter id of each slot, or -1], "pattern":
// {the pattern, how it plays, the page's filters}}. Tests (and scripts) may add "apply_preset_file": a preset file to apply after the
// plugin is loaded instead of a blob.

#include "host/hosted_plugin.h"
#include "pattern.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace scc
{

struct PresetInfo
{
    std::string assetId; ///< sample.cloud asset, empty for a local file
    std::string title;
    std::string product; ///< plugin product slug
    std::string path;    ///< the file it was applied from (UTF-8)
    int revision = 0;    ///< the asset's revision this sound is from, where known: a preset of the user's own; else 0
    bool Empty() const { return title.empty() && path.empty(); }
};

/// The Upload page's form as it was left (EditorUi::UploadForm), kept with the project so that
/// what was typed or filled in over MCP outlives the editor window and a reload.
struct UploadDraft
{
    std::string openedFor; ///< the synth and patch it was filled in for (ChameleonPlugin::UploadKey); empty: no draft
    std::string title, description, tags; ///< tags as typed, comma-separated
    std::string category;                 ///< a category's name; empty: from the patch
    std::string sequence;                 ///< the UploadSequence picked for the preview; "none": the category's phrase; empty: not picked
    std::string license;                  ///< a license slug; empty: the first
    std::string author;
    bool makePublic = false;
    std::string updateId; ///< the user's preset on sample.cloud the sound is to replace; empty: a new preset
    bool Empty() const { return openedFor.empty(); }
    bool operator==(const UploadDraft& o) const
    {
        return openedFor == o.openedFor && title == o.title && description == o.description && tags == o.tags &&
               category == o.category && sequence == o.sequence && license == o.license && author == o.author && makePublic == o.makePublic && updateId == o.updateId;
    }
    bool operator!=(const UploadDraft& o) const { return !(*this == o); }
};

/// What the Presets page is narrowed to and how it is sorted, kept with the project so that closing
/// the window or the project does not lose it.
struct BrowserFilters
{
    std::string query, category, author;
    std::string product;           ///< the picked synth's product slug; empty: every installed one
    std::vector<std::string> tags; ///< presets with all of these
    std::vector<std::string> notTags; ///< and with none of these
    bool hearted = false;
    std::string sort; ///< a column: "title", "synth", "category", "author"; empty: not sorted by one
    bool descending = false;
    bool operator==(const BrowserFilters& o) const
    {
        return query == o.query && category == o.category && author == o.author && product == o.product && tags == o.tags && notTags == o.notTags &&
               hearted == o.hearted && sort == o.sort && descending == o.descending;
    }
    bool operator!=(const BrowserFilters& o) const { return !(*this == o); }
};

/// The Patterns page: what is picked there and how it plays, kept with the project like the filters.
struct PatternFilters
{
    std::string query;
    std::string role, genre, scale; ///< empty: any; genre: a path ("electronic/house")
    std::string voices;             ///< "mono", "poly"; empty: any
    std::string timing;             ///< "straight", "swing", "triplets", "played"; empty: any
    std::vector<std::string> controllers; ///< patterns that move all of these
    int bars = 0;        ///< at most; 0: any
    bool rolled = false; ///< only rolled chords
    bool mine = false;   ///< the user's own instead of the library
    bool operator==(const PatternFilters& o) const
    {
        return query == o.query && role == o.role && genre == o.genre && scale == o.scale && voices == o.voices && timing == o.timing &&
               controllers == o.controllers && bars == o.bars && rolled == o.rolled && mine == o.mine;
    }
    bool operator!=(const PatternFilters& o) const { return !(*this == o); }
};
struct PatternSettings
{
    bool followDaw = true; ///< the DAW's tempo, when it gives one
    double bpm = 0.0;      ///< without it; 0: the pattern's own
    int tonic = -1;        ///< the key to play in, 0 = C; -1: as written. A pattern without a key: semitones up from it
    int octave = 0;
    double roll = 1.0; ///< PatternPlay::roll
    /// How a pattern is played with them; drums stay as they are.
    PatternPlay For(const Pattern& p) const;
    bool operator==(const PatternSettings& o) const
    {
        return followDaw == o.followDaw && bpm == o.bpm && tonic == o.tonic && octave == o.octave && roll == o.roll;
    }
    bool operator!=(const PatternSettings& o) const { return !(*this == o); }
};
struct PatternState
{
    std::shared_ptr<const Pattern> pattern; ///< null: none picked yet
    PatternSettings settings;
    PatternFilters filters;
};

struct ChameleonState
{
    bool hasPlugin = false;
    host::PluginDesc plugin;
    PresetInfo preset;
    std::string applyPresetFile;
    std::vector<uint8_t> blob; ///< the hosted plugin's state (HostedPlugin::SaveState)
    std::vector<int64_t> params; ///< slot -> hosted parameter id, -1 for a free slot; empty: not saved
    UploadDraft upload;
    BrowserFilters browser;
    PatternState pattern;
};

std::vector<uint8_t> SerializeChameleonState(const ChameleonState& s);
bool ParseChameleonState(const std::vector<uint8_t>& bytes, ChameleonState& out);

} // namespace scc
