// The order of a preset list that Chameleon sorts itself (the hearted presets), the same as the server's.
// No network here, so upload-test checks it.

#include "cloud_session.h"

#include <algorithm>
#include <cctype>

namespace sc = samplecloud;

namespace scc
{

namespace
{
std::string JsonString(const nlohmann::json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string LowerAscii(std::string s)
{
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string Trimmed(const std::string& s)
{
    const char* blank = " \t\r\n";
    const size_t from = s.find_first_not_of(blank);
    return from == std::string::npos ? std::string() : s.substr(from, s.find_last_not_of(blank) - from + 1);
}
} // namespace

std::string PresetAuthor(const sc::Asset& a)
{
    if (const auto p = a.raw.find("preset"); p != a.raw.end() && p->is_object())
        if (std::string own = Trimmed(JsonString(*p, "author")); !own.empty()) return own;
    return Trimmed(a.author);
}

void SortPresets(std::vector<sc::Asset>& items, PresetSort by, bool descending)
{
    struct Row
    {
        std::string key, synth, title;
        size_t index = 0;
    };
    std::vector<Row> rows;
    rows.reserve(items.size());
    const bool byColumn = by == PresetSort::Synth || by == PresetSort::Category || by == PresetSort::Author;
    for (size_t i = 0; i < items.size(); ++i)
    {
        const sc::Asset& a = items[i];
        Row r;
        r.index = i;
        r.title = LowerAscii(a.title);
        if (byColumn)
        {
            if (const auto p = a.raw.find("preset"); p != a.raw.end() && p->is_object())
            {
                if (const auto pl = p->find("plugin"); pl != p->end() && pl->is_object()) r.synth = LowerAscii(JsonString(*pl, "name"));
                if (by == PresetSort::Category) r.key = LowerAscii(Trimmed(JsonString(*p, "category")));
            }
            if (by == PresetSort::Synth) r.key = r.synth;
            if (by == PresetSort::Author) r.key = LowerAscii(PresetAuthor(a));
        }
        else
            r.key = r.title;
        rows.push_back(std::move(r));
    }
    std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
        if (a.key != b.key)
        {
            if (a.key.empty() || b.key.empty()) return b.key.empty();
            return descending ? a.key > b.key : a.key < b.key;
        }
        return a.synth != b.synth ? a.synth < b.synth : a.title < b.title;
    });
    std::vector<sc::Asset> sorted;
    sorted.reserve(items.size());
    for (const Row& r : rows) sorted.push_back(std::move(items[r.index]));
    items = std::move(sorted);
}

} // namespace scc
