// The phrases sample.cloud sends (phrase_book.h).

#include "phrase_book.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>

namespace scc
{

namespace
{
constexpr size_t kMaxNotes = 128;
constexpr double kMaxEnd = 20.0;
constexpr double kMaxTail = 10.0;

bool StepOf(const nlohmann::json& x, PhraseStep& s)
{
    if (!x.is_object()) return false;
    const auto n = x.find("n"), start = x.find("start"), length = x.find("length");
    if (n == x.end() || !n->is_number_integer() || start == x.end() || !start->is_number() || length == x.end() || !length->is_number())
        return false;
    s.n = n->get<int>();
    s.start = start->get<double>();
    s.length = length->get<double>();
    s.velocity = 100;
    if (const auto v = x.find("velocity"); v != x.end())
    {
        if (!v->is_number_integer()) return false;
        s.velocity = v->get<int>();
    }
    return std::abs(s.n) <= 127 && std::isfinite(s.start) && std::isfinite(s.length) && s.start >= 0.0 && s.length > 0.0 &&
           s.start + s.length <= kMaxEnd && s.velocity >= 1 && s.velocity <= 127;
}

std::mutex g_mutex;
PhraseBook g_book;
bool g_remembered = false;
std::chrono::steady_clock::time_point g_when;
} // namespace

PhraseBook ParsePhraseBook(const nlohmann::json& j)
{
    PhraseBook book;
    if (!j.is_object()) return book;
    if (const auto t = j.find("tail_max_s"); t != j.end() && t->is_number() && std::isfinite(t->get<double>()))
        book.tailMax = std::clamp(t->get<double>(), 0.0, kMaxTail);
    const auto it = j.find("phrases");
    if (it == j.end() || !it->is_object()) return book;
    for (const auto& [name, notes] : it->items())
    {
        if (name.empty() || name == "category" || !notes.is_array() || notes.empty() || notes.size() > kMaxNotes) continue;
        std::vector<PhraseStep> steps;
        for (const auto& x : notes)
        {
            PhraseStep s;
            if (!StepOf(x, s)) break;
            steps.push_back(s);
        }
        if (steps.size() == notes.size()) book.phrases[name] = std::move(steps);
    }
    return book;
}

bool KnowsPhrase(const PhraseBook& book, const std::string& phrase)
{
    return book.phrases.count(phrase) > 0 || host::IsPreviewPhrase(phrase);
}

std::vector<host::Note> NotesOf(const PhraseBook& book, const std::string& phrase, int root)
{
    const auto it = book.phrases.find(phrase);
    if (it == book.phrases.end()) return host::IsPreviewPhrase(phrase) ? host::PhraseNotes(phrase, root) : std::vector<host::Note>{};
    std::vector<host::Note> out;
    for (const auto& s : it->second)
        out.push_back({s.start, s.length, std::clamp(root + s.n, 0, 127), s.velocity});
    return out;
}

std::vector<std::string> PhraseNames(const PhraseBook& book)
{
    std::vector<std::string> out;
    for (const auto& [name, steps] : book.phrases) out.push_back(name);
    for (const char* own : {"arp-chord", "chord", "bass", "hits", "note"})
        if (!book.phrases.count(own)) out.push_back(own);
    return out;
}

void RememberPhrases(const PhraseBook& book)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_book = book;
    g_remembered = true;
    g_when = std::chrono::steady_clock::now();
}

PhraseBook CurrentPhrases()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_book;
}

double PhrasesAge()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_remembered) return -1.0;
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_when).count();
}

} // namespace scc
