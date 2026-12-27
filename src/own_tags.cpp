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

} // namespace scc
