#pragma once

namespace scc
{
// Windows: from now on, a crash anywhere in the process leaves a minidump in Chameleon's data folder,
// if its crash-dumps folder exists (crash_dumps_win32.cpp). Calls nest; elsewhere they do nothing.
#ifdef _WIN32
void InstallCrashDumps();
void RemoveCrashDumps();
#else
inline void InstallCrashDumps() {}
inline void RemoveCrashDumps() {}
#endif
} // namespace scc
