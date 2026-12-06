#pragma once
// Matching the plugins installed on this computer to sample.cloud plugin products. Runs on the
// client: the list of installed plugins never leaves the computer.

#include "cloud_session.h"
#include "host/hosted_plugin.h"

#include <string>
#include <vector>

namespace scc
{

/// A plugin product with the installed plugin classes that belong to it.
struct InstalledProduct
{
    PluginProduct product;
    std::vector<host::PluginDesc> plugins; ///< CLAP and / or VST3, never empty
    bool byName = false;                   ///< matched by name only (the product lists no ids for them)
};

/// "ABCDEF01-9182-FAEB-..." or "abcdef019182faeb..." -> 32 uppercase hex digits ("" if not an id).
std::string NormalizeVst3Id(const std::string& id);
/// Lowercase letters and digits only: "Odin 2" and "Odin2" are the same name.
std::string NormalizeName(const std::string& name);

/// True if the plugin class is one of the product's (by CLAP id or VST3 class id); byName: matched
/// by name only.
bool PluginIsProduct(const host::PluginDesc& plugin, const PluginProduct& product, bool* byName = nullptr);

/// The products that have at least one installed plugin, in the order of products.
std::vector<InstalledProduct> MatchInstalled(const std::vector<PluginProduct>& products, const std::vector<host::PluginDesc>& installed);

/// Which of the product's installed plugins to load: preferFormat ("clap" / "vst3") if installed.
const host::PluginDesc* PickPlugin(const InstalledProduct& p, const std::string& preferFormat);

/// The product a plugin class belongs to, or nullptr.
const InstalledProduct* ProductOf(const std::vector<InstalledProduct>& installed, const host::PluginDesc& plugin);

} // namespace scc
