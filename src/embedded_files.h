#pragma once
// Files built into the plugin (cmake/EmbedFiles.cmake writes their bytes).

#include <cstddef>

namespace scp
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
} // namespace embedded

} // namespace scp
