// Format names, kept apart from the loaders so that tools can use them without the hosting code.

#include "hosted_plugin.h"

namespace scc::host
{

const char* FormatName(Format f) { return f == Format::Vst3 ? "vst3" : "clap"; }

bool ParseFormat(const std::string& s, Format& out)
{
    if (s == "clap") out = Format::Clap;
    else if (s == "vst3") out = Format::Vst3;
    else return false;
    return true;
}

} // namespace scc::host
