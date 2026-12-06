#pragma once
// Loading plugin shared libraries (the CLAP host; VST3 modules go through the VST3 SDK's Module).

#include <string>

namespace scc::host
{

/// Loads a shared library by UTF-8 path; nullptr and error on failure. Never unloaded.
void* LoadModule(const std::string& utf8Path, std::string& error);
void* ModuleSymbol(void* module, const char* name);
/// A CLAP can be a bundle folder on Windows and Linux too (Contents/x86_64-win/<name>.clap); this
/// is the binary to load for it. Other paths are returned as they are.
std::string ClapBinaryPath(const std::string& utf8Path);
/// A line for the debugger / system log.
void DebugLog(const char* msg);

} // namespace scc::host
