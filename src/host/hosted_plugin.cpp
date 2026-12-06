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

std::unique_ptr<HostedPlugin> LoadPlugin(const PluginDesc& desc, std::string& error)
{
    return desc.format == Format::Vst3 ? LoadVst3Plugin(desc, error) : LoadClapPlugin(desc, error);
}

std::vector<PluginDesc> DescribeModule(Format format, const std::string& utf8Path, std::string& error)
{
    return format == Format::Vst3 ? DescribeVst3Module(utf8Path, error) : DescribeClapModule(utf8Path, error);
}

} // namespace scc::host
