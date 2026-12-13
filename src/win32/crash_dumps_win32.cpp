// Minidumps of crashes, for finding them afterwards. Off unless the folder crash-dumps exists in
// Chameleon's data folder (next to chameleon.ini): then the first few access violations and other
// fatal exceptions in the process each leave a .dmp and a .txt there, whoever handles them later.
// Hosts and Chameleon's own guard (guarded_plugin.cpp) catch crashes before Windows can write a
// report, so this is the only trace they leave. SCC_NO_CRASH_DUMPS=1 turns it off (the crash tests).

#include "crash_dumps.h"

#include "cloud_session.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>

namespace scc
{
namespace
{
namespace fs = std::filesystem;

using WriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                  PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

constexpr int kMaxDumps = 5;

std::mutex g_mutex; // install and remove
void* g_handler = nullptr;
int g_installs = 0;
WriteDumpFn g_writeDump = nullptr;
std::wstring g_folder;
std::atomic<int> g_written{0};

bool Fatal(DWORD code)
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_IN_PAGE_ERROR:
    case 0xC0000374: // heap corruption
    case 0xC0000409: // stack buffer overrun (fast fail)
        return true;
    default:
        return false;
    }
}

// "SAVIHost.exe+0x2ed30" for an address in a loaded module
std::wstring Where(const void* address)
{
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &module))
        return L"?";
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    wchar_t buf[MAX_PATH + 32];
    swprintf(buf, MAX_PATH + 32, L"%s+0x%llx", name ? name + 1 : path,
             static_cast<unsigned long long>(static_cast<const char*>(address) - reinterpret_cast<const char*>(module)));
    return buf;
}

LONG CALLBACK OnException(EXCEPTION_POINTERS* info)
{
    const EXCEPTION_RECORD* rec = info->ExceptionRecord;
    if (!Fatal(rec->ExceptionCode) || g_written.fetch_add(1) >= kMaxDumps) return EXCEPTION_CONTINUE_SEARCH;

    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* exeName = wcsrchr(exe, L'\\');
    wchar_t stem[MAX_PATH + 64];
    swprintf(stem, MAX_PATH + 64, L"%s\\%04u%02u%02u-%02u%02u%02u-%s-%lu-%lu", g_folder.c_str(), t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond, exeName ? exeName + 1 : L"host", GetCurrentProcessId(), GetCurrentThreadId());

    const std::wstring where = Where(rec->ExceptionAddress);
    if (FILE* f = _wfopen((std::wstring(stem) + L".txt").c_str(), L"w"))
    {
        fwprintf(f, L"exception 0x%08lX at %p (%s)\n", rec->ExceptionCode, rec->ExceptionAddress, where.c_str());
        if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
            fwprintf(f, L"%s address 0x%llx\n", rec->ExceptionInformation[0] == 1 ? L"writing" : rec->ExceptionInformation[0] == 8 ? L"executing" : L"reading",
                     static_cast<unsigned long long>(rec->ExceptionInformation[1]));
        fwprintf(f, L"thread %lu of process %lu (%s)\n", GetCurrentThreadId(), GetCurrentProcessId(), exe);
        fclose(f);
    }

    const HANDLE file = CreateFileW((std::wstring(stem) + L".dmp").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), info, FALSE};
        const auto type = MINIDUMP_TYPE(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
                                        MiniDumpWithProcessThreadData);
        g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), file, type, &mei, nullptr, nullptr);
        CloseHandle(file);
    }
    return EXCEPTION_CONTINUE_SEARCH; // whoever would have handled it still does
}
} // namespace

void InstallCrashDumps()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_installs++ > 0) return;
    if (const char* off = std::getenv("SCC_NO_CRASH_DUMPS"); off && *off) return; // crashes on purpose (tests)
    std::error_code ec;
    const fs::path folder = fs::u8path(CloudSession::DataFolder()) / "crash-dumps";
    if (!fs::is_directory(folder, ec)) return;
    const HMODULE dbghelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_writeDump = dbghelp ? reinterpret_cast<WriteDumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump")) : nullptr;
    if (!g_writeDump) return;
    g_folder = folder.wstring();
    g_handler = AddVectoredExceptionHandler(1, &OnException);
}

void RemoveCrashDumps()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_installs == 0 || --g_installs > 0) return;
    // before this module goes: the handler is its code
    if (g_handler) RemoveVectoredExceptionHandler(g_handler);
    g_handler = nullptr;
}
} // namespace scc
