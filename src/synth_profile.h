#pragma once
// Synth profiles: data that says where the meaningful parts of a synth's own state are (its patch
// name, its modulation matrix, ...) and how to read and change them, so that an assistant can work
// with more than the synth's parameters. A profile picks one of the container decoders built in
// here (JSON, JUCE XML, Surge XT, u-he) and addresses values inside it; it carries no code. See
// docs/synth-profiles.md in the SampleCloud repository for the format.
//
// Addressing: for "json" a JSON Pointer (/settings/modulations/{i}/source); for "juce-xml"
// element@attribute (misc@patch_name) or element[key=value]@attribute; for "u-he" SECTION/key
// (VCF0/Cut), #key (a header line: #pgm) or @Key (a field of the meta block: @Author). {i} is a
// slot's index from 0, {n} from 1. A collection field path without a leading '/' or an '@' is
// relative to the item (u-he: item "MM{n}", field "Dest1" -> MM3/Dest1).

#include "host/hosted_plugin.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace scc
{

/// A synth's own state (HostedPlugin::SaveOwnState), decoded so that values can be read and set.
class PatchDoc
{
public:
    virtual ~PatchDoc() = default;
    const std::string& Container() const { return m_container; }
    /// The value at path; false when it is not there.
    virtual bool Get(const std::string& path, nlohmann::json& out) const = 0;
    /// Replaces the value at a path that is there; false otherwise (nothing is added).
    virtual bool Set(const std::string& path, const nlohmann::json& value) = 0;
    /// The state again, with the changes.
    virtual std::vector<uint8_t> Encode() const = 0;
    /// The decoded state, or the part at path, as text, cut at maxChars. maxString > 0: longer
    /// strings (base64 audio and waveforms) show as "<N characters: ...>".
    virtual std::string Dump(const std::string& path, size_t maxChars, size_t maxString = 0) const = 0;
    /// The keys under path that hold numbers (JSON objects), for "keys_of" vocabularies.
    virtual std::vector<std::string> NumericKeys(const std::string& path) const = 0;
    /// The values of a list in the state (u-he's "#ms" lines), for "list_of" vocabularies: code k
    /// is the k-th value.
    virtual std::vector<std::string> List(const std::string& path) const
    {
        (void)path;
        return {};
    }

    // Elements that come and go (XML states: Surge XT keeps each modulation route as a <modrouting>
    // inside its destination parameter). An element is addressed by its tag and its ordinal: the
    // k-th element with that tag inside the first `within` element, in document order.
    struct StateElement
    {
        std::string tag;
        std::string parent;  ///< the tag of the element it is in
        nlohmann::json attrs; ///< name -> value (numbers as numbers)
    };
    /// Elements with tag (any tag if empty) inside the first element `within`; direct: only its children.
    virtual std::vector<StateElement> Elements(const std::string& tag, const std::string& within, bool direct) const
    {
        (void)tag, (void)within, (void)direct;
        return {};
    }
    /// Adds <tag attrs/> as the last child of the first element `parent` inside `within`.
    virtual bool AddElement(const std::string& within, const std::string& parent, const std::string& tag,
                            const std::vector<std::pair<std::string, nlohmann::json>>& attrs)
    {
        (void)within, (void)parent, (void)tag, (void)attrs;
        return false;
    }
    /// Sets (or adds) an attribute of the ordinal-th element tag inside within.
    virtual bool SetElementAttr(const std::string& within, const std::string& tag, int ordinal, const std::string& attr, const nlohmann::json& value)
    {
        (void)within, (void)tag, (void)ordinal, (void)attr, (void)value;
        return false;
    }
    /// Removes the ordinal-th element tag inside within, with what it holds.
    virtual bool RemoveElement(const std::string& within, const std::string& tag, int ordinal)
    {
        (void)within, (void)tag, (void)ordinal;
        return false;
    }

protected:
    std::string m_container;
};

/// Whether a value read back from a synth is the one written: numbers within 1e-4, a number and its
/// text ("300" and 300) alike.
bool ValuesMatch(const nlohmann::json& a, const nlohmann::json& b);

/// Base64 (RFC 4648) to bytes; false on characters outside the alphabet.
bool DecodeBase64(const std::string& text, std::vector<uint8_t>& out);

/// Decodes state with a container decoder: "json", "juce-xml", "surge", "u-he", or "" to try each.
/// Null and error if the state is not that.
std::unique_ptr<PatchDoc> DecodePatch(const std::string& container, const std::vector<uint8_t>& state, std::string& error);

/// A u-he state's .h2p text, without the length header VST3 puts before it and the NULs after it;
/// false if the state is not a u-he patch.
bool UheStateText(const std::vector<uint8_t>& state, std::string& text);
/// .h2p text (up to a NUL) as a state shaped like `like`, a u-he state: its length header, if it
/// has one, and the bytes after its text. False if like is not a u-he state.
bool UheStateLike(const std::vector<uint8_t>& like, const std::string& text, std::vector<uint8_t>& out);

struct SynthProfile
{
    nlohmann::json j;   ///< the profile as written
    std::string id;
    std::string title;
    std::string source; ///< "built-in" or the file it came from
};

/// The profiles: those built into Chameleon, replaced (by id) by those sample.cloud sent
/// (RememberServerProfiles), then by files in overrideDir (*.json), with the new ones of each.
/// problems: files that could not be read.
std::vector<SynthProfile> LoadProfiles(const std::string& overrideDir, std::vector<std::string>* problems = nullptr);

/// Takes the profiles of GET /v1/synth-profiles ({"profiles": [...]}) that this Chameleon can read:
/// a decoder it has, requires.chameleon not newer than version, at most 256 KB each. They stay for
/// the process; LoadProfiles puts them over the built-in ones. fresh: false for a copy read from
/// the disk cache (ServerProfilesAge stays as it was). Returns how many it took; problems: the
/// profiles skipped and why.
size_t RememberServerProfiles(const nlohmann::json& response, const std::string& version, bool fresh, std::vector<std::string>* problems = nullptr);
/// Seconds since profiles came from sample.cloud in this process, or -1.
double ServerProfilesAge();
/// Whether a version ("0.1.13") is at least another.
bool VersionAtLeast(const std::string& version, const std::string& least);
/// Reads one profile; false and error if it is not a schema-1 profile.
bool ParseProfile(const std::string& text, SynthProfile& out, std::string& error);
/// The profile for a plugin class (by its CLAP id or VST3 class id), or nullptr.
const SynthProfile* MatchProfile(const std::vector<SynthProfile>& profiles, const host::PluginDesc& plugin);

struct DescribeOptions
{
    bool vocabularies = false;   ///< list each vocabulary's values
    std::string vocabularyQuery; ///< only values containing this (case-insensitive)
    bool emptyItems = false;     ///< free slots too
};

/// The patch as the profile sees it: fields, the used items of each collection, hints.
nlohmann::json DescribePatch(const SynthProfile& profile, const PatchDoc& doc, const DescribeOptions& options = {});

/// One item of a collection as describe shows it (values by name), or null if the index is out of range.
nlohmann::json ReadItem(const SynthProfile& profile, const PatchDoc& doc, const std::string& collection, int index);

struct ItemEdit
{
    std::string collection;
    int index = -1;      ///< -1: the first free item (element collections: a new item)
    nlohmann::json set;  ///< field -> value (names from the vocabulary, or raw values)
    bool clear = false;  ///< free the item (then set, if any)
};

/// Changes an item in doc. index: the item changed. False and error (naming what is allowed) when a
/// field, a value or the index does not fit the profile.
bool EditCollection(const SynthProfile& profile, PatchDoc& doc, const ItemEdit& edit, int& index, std::string& error);

/// True if the item at index of the doc has the values edit.set asked for (after a synth reloaded it).
bool ItemMatches(const SynthProfile& profile, const PatchDoc& doc, const ItemEdit& edit, int index);

/// Whether a collection holds elements that come and go (kind "elements", Surge XT's routes)
/// rather than fixed slots. Its items are added without an index and removed with clear.
bool IsElementCollection(const SynthProfile& profile, const std::string& collection);
/// Whether doc has an item with the same key fields (destination, source...) as item, which is
/// one ReadItem returned: to check that a removed item stayed removed.
bool ItemPresent(const SynthProfile& profile, const PatchDoc& doc, const std::string& collection, const nlohmann::json& item);

/// Checks a JSON state (Vital) before the synth gets it, against the one it has now: a value may not
/// change its type, and a number may not become null (what NaN turns into in JSON). Synths answer
/// those with "the preset is corrupted" or worse. Empty when it is fine or the states are not JSON,
/// else what is wrong and where: "invalid value at /settings/osc_1_tune: expected a number, got null".
std::string CheckStateTypes(const std::vector<uint8_t>& now, const std::vector<uint8_t>& next);

// ------------------------------------------------------------------------------------------ assets
// An asset is a part of the state replaced whole, such as one of Vital's wavetables. The profile's
// "assets" name its slots, how to summarize one, where its library files are, and a generator: a
// codec built in here ("frames-f32-base64") filling the profile's template.

/// What the slots of each asset kind hold now: kind -> {title, description, slots: {slot: summary}}.
nlohmann::json DescribeAssets(const SynthProfile& profile, const PatchDoc& doc);

/// The summary of one asset (name, sources, keyframes...) as the profile defines it.
nlohmann::json AssetSummary(const SynthProfile& profile, const std::string& kind, const nlohmann::json& asset);

struct AssetEntry
{
    std::string id;     ///< the file's path under the library folder, "#k" for the k-th asset inside it
    nlohmann::json summary;
};

/// The library of an asset kind, filtered by query (name or file, case-insensitive). folders: the
/// library folders found.
std::vector<AssetEntry> ListAssetLibrary(const SynthProfile& profile, const std::string& kind, const std::string& query,
                                         std::vector<std::string>* folders, std::string& error);
/// One library asset by its id.
bool LoadLibraryAsset(const SynthProfile& profile, const std::string& kind, const std::string& id, nlohmann::json& asset, std::string& error);
/// An asset made by the kind's generator from spec (frames, morph, name). False and error when the
/// spec does not fit.
bool GenerateAsset(const SynthProfile& profile, const std::string& kind, const nlohmann::json& spec, nlohmann::json& asset, std::string& error);
struct AssetReadOptions
{
    std::vector<int> frames; ///< keyframe indexes; empty: all
    int harmonics = 16;      ///< per frame, from harmonic 1
    int points = 32;         ///< the frame's shape at this many points
};

/// An asset with its waveforms decoded by the profile's "frames" codec: per keyframe its position,
/// harmonic amplitudes and phases (the form set_asset's generate takes), its shape at a few points,
/// peak, RMS and DC. Other parts are shown with long strings shortened.
nlohmann::json ReadAsset(const SynthProfile& profile, const std::string& kind, const nlohmann::json& asset, const AssetReadOptions& options,
                         std::string& error);

/// Puts an asset into a slot of doc. slot: a slot name ("osc_1"; "osc 1" and "1" work too); out:
/// the slot's name.
bool SetAsset(const SynthProfile& profile, PatchDoc& doc, const std::string& kind, const std::string& slot, const nlohmann::json& asset,
              std::string& slotName, std::string& error);
/// Where a slot of an asset kind is in the state (slot names as SetAsset takes them).
bool AssetSlotPath(const SynthProfile& profile, const std::string& kind, const std::string& slot, std::string& path, std::string& slotName,
                   std::string& error);

/// The state values a "bypass" group of the profile sets (the effects off, an oscillator off), or
/// false and error naming the groups there are.
bool BypassValues(const SynthProfile& profile, const std::string& group, std::vector<std::pair<std::string, nlohmann::json>>& values,
                  std::string& error);

/// The asset in a slot of doc (slot names as SetAsset takes them).
bool GetAsset(const SynthProfile& profile, const PatchDoc& doc, const std::string& kind, const std::string& slot, nlohmann::json& asset,
              std::string& slotName, std::string& error);

} // namespace scc
