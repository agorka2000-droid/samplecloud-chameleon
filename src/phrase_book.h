#pragma once
// The phrases sample.cloud plays presets through, as its server defines them (SampleCloud
// packages/core/src/phrases.ts) and sends them: in upload-config and in GET /v1/phrases. Chameleon
// plays the notes it was sent, so a phrase changes or a new one comes without a Chameleon release;
// its own copy (host::PhraseNotes) plays only a phrase the server has not sent.
//
// Threads: the parsing functions are pure; the remembered book is guarded and may be read anywhere.

#include "host/preview_render.h"

#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace scc
{

/// One note of a phrase: semitones from the root, seconds from the start, seconds held, velocity.
struct PhraseStep
{
    int n = 0;
    double start = 0.0, length = 0.5;
    int velocity = 100;
};

struct PhraseBook
{
    std::map<std::string, std::vector<PhraseStep>> phrases; ///< as the server sent them
    double tailMax = 2.0;                                   ///< the longest release tail, seconds
};

/// The "phrases" and "tail_max_s" of upload-config or GET /v1/phrases. A phrase whose notes break
/// the renderer's limits (1 to 128 notes, all ending within 20 s) is left out.
PhraseBook ParsePhraseBook(const nlohmann::json& j);

/// A phrase the server sent or one Chameleon knows itself (host::IsPreviewPhrase).
bool KnowsPhrase(const PhraseBook& book, const std::string& phrase);
/// The notes of a phrase at root: the server's when it sent the phrase, else Chameleon's own; empty
/// for an unknown phrase.
std::vector<host::Note> NotesOf(const PhraseBook& book, const std::string& phrase, int root);
/// Every phrase KnowsPhrase takes: the server's, then Chameleon's own that it did not send.
std::vector<std::string> PhraseNames(const PhraseBook& book);

/// The book sample.cloud sent last, for every instance in the process (render, listen and uploads).
void RememberPhrases(const PhraseBook& book);
PhraseBook CurrentPhrases();
/// Seconds since RememberPhrases; negative: never.
double PhrasesAge();

} // namespace scc
