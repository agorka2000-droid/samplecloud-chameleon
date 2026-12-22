#pragma once
// Files built into the plugin (cmake/EmbedFiles.cmake writes their bytes).

#include <cstddef>

namespace scc
{

struct EmbeddedFile
{
    const unsigned char* data;
    size_t size;
};

namespace embedded
{
// IBM Plex Sans Condensed, SIL Open Font License 1.1 (resources/fonts/OFL.txt)
EmbeddedFile FontRegular();
EmbeddedFile FontMedium();
EmbeddedFile FontSemiBold();
// synth profiles (profiles/*.json, synth_profile.h)
EmbeddedFile ProfileVital();
EmbeddedFile ProfileOdin2();
EmbeddedFile ProfileSurgeXt();
EmbeddedFile ProfileVaporizer2();
EmbeddedFile ProfilePodolski();
EmbeddedFile ProfileTyrellN6();
EmbeddedFile ProfileZebralette3();
EmbeddedFile ProfileBazilleCM();
} // namespace embedded

} // namespace scc
