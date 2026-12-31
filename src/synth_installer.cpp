#include "synth_installer.h"

#include "cloud_session.h"
#include "plugin_registry.h"

#include <nlohmann/json.hpp>
#include <samplecloud/http.h>
#include <samplecloud/sha256.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#else
#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <crt_externs.h>
#define SCC_INSTALL_ENVIRON (*_NSGetEnviron())
#else
extern char** environ;
#define SCC_INSTALL_ENVIRON environ
#endif
#endif

namespace fs = std::filesystem;

namespace scc
{

namespace
{
constexpr int kToolTimeoutMs = 120000;

std::string Lower(std::string s)
{
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool StartsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

#ifdef _WIN32
/// Runs a program of Windows itself, without a window, in folder. Returns its exit code, or -1.
int RunTool(const std::wstring& exe, const std::wstring& args, const fs::path& folder, const std::atomic<bool>& quit)
{
    wchar_t sys[MAX_PATH] = {};
    if (!GetSystemDirectoryW(sys, MAX_PATH)) return -1;
    const std::wstring path = std::wstring(sys) + L"\\" + exe;
    std::wstring cmd = L"\"" + path + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(path.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, folder.c_str(), &si, &pi)) return -1;
    DWORD wait = WAIT_TIMEOUT;
    for (int waited = 0; waited < kToolTimeoutMs && wait == WAIT_TIMEOUT && !quit; waited += 100) wait = WaitForSingleObject(pi.hProcess, 100);
    DWORD code = 1;
    if (wait == WAIT_TIMEOUT)
    {
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    else
        GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}
#else
int RunTool(const std::vector<std::string>& command, const std::atomic<bool>& quit)
{
    std::vector<char*> argv;
    for (const auto& a : command) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (posix_spawn(&pid, argv[0], nullptr, nullptr, argv.data(), SCC_INSTALL_ENVIRON) != 0) return -1;
    int status = 0;
    for (int waited = 0; waited < kToolTimeoutMs && !quit; waited += 50)
    {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (w < 0 && errno != EINTR) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -1;
}
#endif

/// Unpacks a zip in work into the folder out next to it, with the system's own tool.
bool Unzip(const fs::path& work, const std::string& zip, const std::string& out, const std::atomic<bool>& quit)
{
#ifdef _WIN32
    // relative names: the folder may have letters the tool's command line cannot carry
    const std::wstring wzip(zip.begin(), zip.end()), wout(out.begin(), out.end());
    return RunTool(L"tar.exe", L"-xf " + wzip + L" -C " + wout, work, quit) == 0;
#elif defined(__APPLE__)
    return RunTool({"/usr/bin/ditto", "-x", "-k", (work / zip).string(), (work / out).string()}, quit) == 0; // keeps links and permissions
#else
    return RunTool({"/usr/bin/unzip", "-q", (work / zip).string(), "-d", (work / out).string()}, quit) == 0;
#endif
}

#ifdef _WIN32
/// Marks a file as downloaded from url, as a browser does: Windows then checks who made it before it runs.
bool MarkDownloaded(const fs::path& file, const std::string& url)
{
    std::ofstream zone(fs::path(file) += L":Zone.Identifier", std::ios::binary | std::ios::trunc);
    zone << "[ZoneTransfer]\r\nZoneId=3\r\nHostUrl=" << url << "\r\n";
    zone.close();
    return bool(zone);
}
#endif

/// Opens the author's disk image or installer as a double click would: with no switches, so that the
/// system asks what it always asks and the user goes through the author's steps. What went wrong, or "".
std::string OpenInstaller(const fs::path& file, const std::string& url, const std::atomic<bool>& quit)
{
    const std::string failed = "Could not open the installer: " + file.u8string();
#ifdef _WIN32
    (void)quit;
    // a development server's file comes from this computer
    if (!StartsWith(url, "http://127.0.0.1:") && !MarkDownloaded(file, url)) return failed;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const std::wstring path = file.wstring(), folder = file.parent_path().wstring();
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOASYNC; // this thread has no message loop; what Windows asks or warns about shows
    info.lpVerb = L"open";
    info.lpFile = path.c_str();
    info.lpDirectory = folder.c_str();
    info.nShow = SW_SHOWNORMAL;
    const bool opened = ShellExecuteExW(&info) != FALSE;
    const DWORD error = opened ? 0 : GetLastError();
    if (SUCCEEDED(com)) CoUninitialize();
    if (opened) return {};
    return error == ERROR_CANCELLED ? "The installer was not started: Windows was told not to run it." : failed + " (error " + std::to_string(error) + ")";
#elif defined(__APPLE__)
    (void)url;
    return RunTool({"/usr/bin/open", file.string()}, quit) == 0 ? std::string() : failed;
#else
    (void)url;
    (void)quit;
    return failed; // sample.cloud lists none for Linux
#endif
}

/// A record of what was put where: only these files are Chameleon's to update or remove later.
void RememberInstalled(const std::string& slug, const std::string& version, const std::vector<fs::path>& placed)
{
    const fs::path file = fs::u8path(CloudSession::DataFolder()) / "installed-synths.json";
    std::stringstream ss;
    ss << std::ifstream(file, std::ios::binary).rdbuf();
    auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (!j.is_object()) j = nlohmann::json::object();
    auto paths = nlohmann::json::array();
    for (const auto& p : placed) paths.push_back(p.u8string());
    j[slug] = {{"version", version}, {"paths", paths}};
    std::ofstream(file, std::ios::binary | std::ios::trunc) << j.dump(1, ' ', false, nlohmann::json::error_handler_t::replace);
}

/// Scans the plug-in folders and waits for the end of it; what is wrong with the new plug-ins, or "".
std::string ScanPlaced(const std::vector<fs::path>& placed, const std::atomic<bool>& quit)
{
    auto& registry = PluginRegistry::Instance();
    const auto wait = [&] {
        while (!quit && registry.Read().scanning) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    wait(); // one that runs may have passed the folder already
    if (quit) return {};
    registry.Scan(true);
    wait();
    std::string error;
    for (const auto& e : registry.Read().entries)
        for (const auto& p : placed)
        {
            // TAL and Firefly keep the CLAP in a folder of the same name
            const std::string at = Lower(fs::u8path(e.path).lexically_normal().u8string()), in = Lower(p.lexically_normal().u8string());
            if (at != in && !StartsWith(at, (in + char(fs::path::preferred_separator)).c_str())) continue;
            if (e.ok) return {};
            error = e.error;
        }
    return error.empty() ? std::string() : "Installed, but it does not load here: " + error;
}
} // namespace

SynthInstaller& SynthInstaller::Instance()
{
    static SynthInstaller i;
    return i;
}

SynthInstaller::~SynthInstaller()
{
    // Normally Shutdown() ran already, as for PluginRegistry.
    m_quit = true;
    if (m_thread.joinable()) m_thread.detach();
}

void SynthInstaller::Start(const std::string& slug, const SynthBuild& build)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (const auto it = m_states.find(slug); it != m_states.end() && it->second.Busy()) return;
    State s;
    s.total = build.Size();
    m_states[slug] = s;
    m_jobs.push_back({slug, build});
    if (m_running) return;
    if (m_thread.joinable()) m_thread.join(); // the last run, finished
    m_quit = false;
    m_running = true;
    m_thread = std::thread([this] { Run(); });
}

void SynthInstaller::Cancel(const std::string& slug)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_current == slug)
    {
        m_cancel = true;
        return;
    }
    const auto job = std::find_if(m_jobs.begin(), m_jobs.end(), [&](const Job& j) { return j.slug == slug; });
    if (job == m_jobs.end()) return;
    m_jobs.erase(job);
    m_states.erase(slug);
}

std::map<std::string, SynthInstaller::State> SynthInstaller::Read()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_states;
}

void SynthInstaller::Shutdown()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex); // Run() must not take the cancel back
        m_quit = true;
        m_cancel = true;
    }
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_jobs.clear();
    for (auto it = m_states.begin(); it != m_states.end();) it = it->second.Busy() ? m_states.erase(it) : std::next(it);
}

void SynthInstaller::Set(const std::string& slug, Stage stage)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_states[slug].stage = stage;
}

void SynthInstaller::Run()
{
    for (;;)
    {
        Job job;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_quit || m_jobs.empty())
            {
                m_running = false;
                return;
            }
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
            m_current = job.slug;
            m_cancel = false;
        }
        const std::string error = Install(job);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_current.clear();
        State& s = m_states[job.slug];
        if (m_cancel && s.stage == Stage::Downloading)
            m_states.erase(job.slug);
        else if (!error.empty())
        {
            s.stage = Stage::Failed;
            s.error = error;
        }
        else
            s.stage = job.build.installer ? Stage::Opened : Stage::Done;
    }
}

std::string SynthInstaller::Install(const Job& job)
{
    Set(job.slug, Stage::Downloading);
    const fs::path work = fs::u8path(CloudSession::DataFolder()) / "synth-downloads" / fs::u8path(job.slug);
    std::error_code ec;
    fs::remove_all(work, ec);
    if (ec && job.build.installer) return "Its installer is still open. Finish there, or close it and try again.";
    fs::create_directories(work / "files", ec);
    if (ec) return "Could not make the folder " + work.u8string() + ": " + ec.message();
    struct Cleanup
    {
        fs::path folder;
        ~Cleanup()
        {
            std::error_code e;
            if (!folder.empty()) fs::remove_all(folder, e);
        }
    } cleanup{work};

    const auto transport = samplecloud::MakeDefaultTransport();
    int64_t before = 0;
    for (const auto& f : job.build.files)
    {
        const std::string name = DownloadFileName(f.url);
        samplecloud::Sha256 hash;
        int64_t size = 0;
        bool written = true;
        std::ofstream out(work / name, std::ios::binary | std::ios::trunc);
        samplecloud::HttpRequest rq;
        rq.url = f.url;
        const auto r = transport->Execute(
            rq,
            [&](const char* data, std::size_t n) {
                size += int64_t(n);
                if (size > f.size) return false; // not the file that was checked
                hash.Update(data, n);
                written = bool(out.write(data, std::streamsize(n)));
                std::lock_guard<std::mutex> lock(m_mutex);
                m_states[job.slug].done = before + size;
                return written;
            },
            &m_cancel);
        out.close();
        if (m_cancel) return {};
        if (!written || (r && r->IsSuccess() && !out)) return "Could not save the download to " + work.u8string() + ". Is the disk full?";
        if (size > f.size || (r && r->IsSuccess() && (size != f.size || hash.FinishHex() != f.sha256)))
            return "The author's file is not the one sample.cloud checked, so it was not installed. Get it from the website instead.";
        if (!r) return "Could not download it: " + r.error().message;
        if (!r->IsSuccess()) return "Could not download it: the author's site answered " + std::to_string(r->status) + ".";
        before += f.size;
    }

    Set(job.slug, Stage::Installing);
    if (job.build.installer)
    {
        // what is on the disk now, not only what came over the network
        const auto& f = job.build.files[0];
        const fs::path file = work / DownloadFileName(f.url);
        if (const auto hash = samplecloud::Sha256File(file); !hash || *hash != f.sha256) return "The downloaded installer changed on the disk, so it was not opened.";
        const std::string error = OpenInstaller(file, f.url, m_quit);
        if (error.empty()) cleanup.folder.clear(); // the open installer is read from there; the next install clears it
        return error;
    }
    for (const auto& f : job.build.files)
        if (!Unzip(work, DownloadFileName(f.url), "files", m_quit)) return m_quit ? std::string() : "Could not unpack " + DownloadFileName(f.url) + ".";
    const auto modules = FindPluginModules(work / "files");
    if (modules.empty()) return "There is no plug-in in the download.";
    std::vector<fs::path> placed;
    if (const std::string error = PlacePluginModules(modules, UserPluginFolder, placed); !error.empty()) return error;
    RememberInstalled(job.slug, job.build.version, placed);
    return ScanPlaced(placed, m_quit);
}

} // namespace scc
