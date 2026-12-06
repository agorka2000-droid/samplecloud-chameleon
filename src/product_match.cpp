#include "product_match.h"

#include <algorithm>
#include <cctype>

namespace scc
{

std::string NormalizeVst3Id(const std::string& id)
{
    std::string out;
    for (char c : id)
    {
        if (std::isxdigit(static_cast<unsigned char>(c)))
            out += char(std::toupper(static_cast<unsigned char>(c)));
        else if (c != '-' && c != '{' && c != '}' && c != ' ')
            return {};
    }
    return out.size() == 32 ? out : std::string();
}

std::string NormalizeName(const std::string& name)
{
    std::string out;
    for (char c : name)
        if (std::isalnum(static_cast<unsigned char>(c))) out += char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

namespace
{
bool SameText(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}
} // namespace

bool PluginIsProduct(const host::PluginDesc& plugin, const PluginProduct& product, bool* byName)
{
    if (byName) *byName = false;
    const auto& ids = plugin.format == host::Format::Clap ? product.clapIds : product.vst3ClassIds;
    if (plugin.format == host::Format::Clap)
    {
        for (const auto& id : ids)
            if (SameText(id, plugin.id)) return true;
    }
    else
    {
        const std::string mine = NormalizeVst3Id(plugin.id);
        for (const auto& id : ids)
            if (!mine.empty() && NormalizeVst3Id(id) == mine) return true;
    }
    // A product that lists no ids of this format: the same name will do.
    if (ids.empty() && !product.name.empty() && NormalizeName(product.name) == NormalizeName(plugin.name))
    {
        if (byName) *byName = true;
        return true;
    }
    return false;
}

std::vector<InstalledProduct> MatchInstalled(const std::vector<PluginProduct>& products, const std::vector<host::PluginDesc>& installed)
{
    std::vector<InstalledProduct> out;
    for (const auto& product : products)
    {
        InstalledProduct ip;
        ip.product = product;
        bool anyById = false;
        for (const auto& plugin : installed)
        {
            bool byName = false;
            if (!PluginIsProduct(plugin, product, &byName)) continue;
            ip.plugins.push_back(plugin);
            anyById = anyById || !byName;
        }
        ip.byName = !anyById;
        if (!ip.plugins.empty()) out.push_back(std::move(ip));
    }
    return out;
}

const host::PluginDesc* PickPlugin(const InstalledProduct& p, const std::string& preferFormat)
{
    host::Format want = host::Format::Clap;
    host::ParseFormat(preferFormat, want);
    for (const auto& d : p.plugins)
        if (d.format == want) return &d;
    return p.plugins.empty() ? nullptr : &p.plugins.front();
}

const InstalledProduct* ProductOf(const std::vector<InstalledProduct>& installed, const host::PluginDesc& plugin)
{
    for (const auto& ip : installed)
        for (const auto& d : ip.plugins)
            if (d.format == plugin.format && d.id == plugin.id) return &ip;
    return nullptr;
}

} // namespace scc
