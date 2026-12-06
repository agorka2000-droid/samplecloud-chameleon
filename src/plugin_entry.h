#pragma once
// Entry functions of the static plugin library; clap_entry.cpp turns them into the exported
// clap_entry of the .clap (and the scanner export), and clap-wrapper links the same library into
// the .vst3.

#include <clap/clap.h>

bool scc_entry_init(const char* pluginPath);
void scc_entry_deinit();
const void* scc_entry_get_factory(const char* factoryId);
/// The out-of-process scanner's work (scan_process.h): UTF-8 arguments, returns the exit code.
int scc_run_scan_child(const char* format, const char* modulePath, const char* outPath);
