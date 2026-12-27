// The user's own tags on presets: the rules sample.cloud has for them (its docs/user-tags.md).

#include "cloud_session.h"

#include <algorithm>
#include <cctype>

namespace scc
{

std::string CloudSession::CleanTag(const std::string& tag)
{
    std::string t;
    for (const char c : tag)
        if (static_cast<unsigned char>(c) > ' ')
            t += static_cast<unsigned char>(c) < 0x80 ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : c; // the server lowers the rest
        else if (!t.empty() && t.back() != ' ')
            t += ' ';
    while (!t.empty() && t.back() == ' ') t.pop_back();
    while (!t.empty() && (t.front() == '#' || t.front() == ' ')) t.erase(0, 1);
    if (t == "mono" || t == "monophony") return "monophonic";
    if (t == "poly" || t == "polyphony") return "polyphonic";
    return t;
}

std::string CloudSession::OppositeVoice(const std::string& tag)
{
    return tag == "monophonic" ? "polyphonic" : tag == "polyphonic" ? "monophonic" : "";
}

std::vector<std::string> CloudSession::WithTagChanges(std::vector<std::string> own, const std::vector<std::string>& add, const std::vector<std::string>& remove)
{
    const auto drop = [&](const std::string& t) { own.erase(std::remove(own.begin(), own.end(), t), own.end()); };
    for (const auto& t : remove) drop(t);
    for (const auto& t : add)
    {
        drop(OppositeVoice(t));
        drop(t);
        own.push_back(t);
    }
    return own;
}

std::vector<std::string> CloudSession::SuggestTags(const std::vector<std::string>& recent, const std::map<std::string, int64_t>& counts, const std::vector<std::string>& pub,
                                                   const std::vector<std::string>& own, const std::string& typed, size_t most)
{
    std::vector<std::string> out;
    const auto has = [](const std::vector<std::string>& l, const std::string& t) { return std::find(l.begin(), l.end(), t) != l.end(); };
    const auto offer = [&](const std::string& t) {
        if (out.size() >= most || has(out, t) || has(own, t) || has(pub, t) || t.find(typed) == std::string::npos) return;
        if (const auto other = OppositeVoice(t); !other.empty() && has(pub, other)) return; // everyone sees the other one
        out.push_back(t);
    };
    for (const auto& t : recent)
        if (out.size() + 3 < most) offer(t); // leaves room for the two voices and a common tag
    offer("polyphonic");
    offer("monophonic");
    std::vector<std::pair<int64_t, std::string>> known;
    for (const auto& [t, n] : counts) known.push_back({-n, t});
    std::sort(known.begin(), known.end());
    for (const auto& [n, t] : known) offer(t);
    return out;
}

} // namespace scc
