#include "hosted_plugin.h"

namespace scc::host
{

std::unique_ptr<HostedPlugin> LoadPlugin(const PluginDesc& desc, std::string& error)
{
    return desc.format == Format::Vst3 ? LoadVst3Plugin(desc, error) : LoadClapPlugin(desc, error);
}

std::vector<PluginDesc> DescribeModule(Format format, const std::string& utf8Path, std::string& error)
{
    return format == Format::Vst3 ? DescribeVst3Module(utf8Path, error) : DescribeClapModule(utf8Path, error);
}

} // namespace scc::host
