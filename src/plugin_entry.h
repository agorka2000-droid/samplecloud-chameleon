#pragma once
// Entry functions of the static plugin library; clap_entry.cpp turns them into the exported
// clap_entry of the .clap, and clap-wrapper links the same library into the .vst3 / .component.

#include <clap/clap.h>

bool scp_entry_init(const char* pluginPath);
void scp_entry_deinit();
const void* scp_entry_get_factory(const char* factoryId);
