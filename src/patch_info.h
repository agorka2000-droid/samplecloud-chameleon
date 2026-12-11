#pragma once
// What a synth's own state says about the patch it plays: its name, author, category and comment.
// Synths keep these in their state in a few common shapes, and the upload form starts from them:
//   - JSON keys: Vital's "preset_name", "author", "preset_style", "comments"; also "presetName",
//     "patch_name", "patchName", "program_name", "programName";
//   - XML: Surge XT's <meta name=".." category=".." comment=".." author=".."/>, and attributes
//     such as presetName="..", patchName="..", programName="..".
// The search runs over the raw state bytes, so it works for any format's state layout.

#include <cstdint>
#include <string>
#include <vector>

namespace scc
{

struct PatchInfo
{
    std::string name;     ///< empty when the state has none, or only a placeholder like "Init"
    std::string author;
    std::string category; ///< the synth's own word: "Bass", "Leads", ...
    std::string comment;
    bool Empty() const { return name.empty() && author.empty() && category.empty() && comment.empty(); }
};

PatchInfo ReadPatchInfo(const std::vector<uint8_t>& state);

/// "Init", "Default", "Untitled" and the like: names that say nothing about the sound.
bool IsPlaceholderPatchName(const std::string& name);

/// A preset name from a value that may be a file path: the file name without its extension.
std::string PatchNameFromValue(std::string value);

} // namespace scc
