// A hosted plugin behind a guard: every call into it runs where a crash in the plugin (an access
// violation, a C++ exception it lets out) is caught instead of taking the DAW down. After the first
// one the plugin is dead to Chameleon: no more calls, silence, and it is never destroyed (its
// destructor would run the broken code again). Windows only: elsewhere the calls go straight through.

#include "dialog_label.h"
#include "hosted_plugin.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace scc::host
{
namespace
{
#ifdef _WIN32
int Filter(DWORD code, DWORD* out)
{
    *out = code;
    return EXCEPTION_EXECUTE_HANDLER;
}
/// Runs fn(ctx); false when it raised a structured exception (no C++ objects in this frame).
bool SehCall(void (*fn)(void*), void* ctx, DWORD* code)
{
    __try
    {
        fn(ctx);
        return true;
    }
    __except (Filter(GetExceptionCode(), code))
    {
        return false;
    }
}
#endif

/// Runs f where a crash or an exception in it is caught: empty when it returned, else what broke.
template <class F>
std::string Guarded(F& f)
{
#ifdef _WIN32
    struct Ctx
    {
        F* f;
        bool threw;
    } ctx{&f, false};
    DWORD code = 0;
    const bool ok = SehCall(
        [](void* p) {
            auto* c = static_cast<Ctx*>(p);
            try
            {
                (*c->f)();
            }
            catch (...)
            {
                c->threw = true;
            }
        },
        &ctx, &code);
    if (ok && !ctx.threw) return {};
    if (ctx.threw) return "an exception";
    char buf[48];
    std::snprintf(buf, sizeof(buf), "a crash, 0x%08lX", static_cast<unsigned long>(code));
    return buf;
#else
    f();
    return {};
#endif
}

class GuardedPlugin final : public HostedPlugin
{
    /// Names the synth and what it loads in the title of its message boxes, and keeps what they said.
    struct Labeled
    {
        GuardedPlugin& p;
        DialogLabel label;
        Labeled(GuardedPlugin& plugin, const std::string& fallback)
            : p(plugin), label(p.m_desc.name + ": " + (p.m_nextName.empty() ? fallback : p.m_nextName))
        {
            p.m_nextName.clear();
            p.m_loadMessage.clear();
        }
        ~Labeled()
        {
            p.m_loadMessage = label.Message();
            p.m_lastLoad = std::chrono::steady_clock::now();
        }
    };

public:
    explicit GuardedPlugin(std::unique_ptr<HostedPlugin> inner) : m_inner(std::move(inner))
    {
        m_desc = m_inner->Desc();
        m_inner->onParamsChanged = [this](bool listChanged) {
            if (onParamsChanged) onParamsChanged(listChanged);
        };
        m_inner->onEditorResize = [this](uint32_t w, uint32_t h) {
            if (onEditorResize) onEditorResize(w, h);
        };
        m_inner->onStateDirty = [this] {
            if (onStateDirty) onStateDirty();
        };
        m_inner->onRestartRequested = [this] {
            if (onRestartRequested) onRestartRequested();
        };
    }

    ~GuardedPlugin() override
    {
        // a plugin that crashed is left as it is: its cleanup is the code that broke
        if (m_crashed) (void)m_inner.release();
    }

    bool Crashed() const override { return m_crashed; }
    std::string CrashReport() const override
    {
        std::lock_guard<std::mutex> lock(m_reportMutex);
        return m_report;
    }

    bool Activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override
    {
        return Call("activating", false, [&] { return m_inner->Activate(sampleRate, minFrames, maxFrames); });
    }
    void Deactivate() override { Do("deactivating", [&] { m_inner->Deactivate(); }); }
    bool IsActive() const override { return !m_crashed && m_inner->IsActive(); }
    uint32_t Latency() override { return Call("reporting its latency", 0u, [&] { return m_inner->Latency(); }); }

    bool SaveState(std::vector<uint8_t>& out) override { return Call("saving its state", false, [&] { return m_inner->SaveState(out); }); }
    bool LoadState(const std::vector<uint8_t>& data) override
    {
        const Labeled label(*this, "a saved sound");
        return Call("loading a state", false, [&] { return m_inner->LoadState(data); });
    }
    bool SaveOwnState(std::vector<uint8_t>& out) override
    {
        return Call("saving its state", false, [&] { return m_inner->SaveOwnState(out); });
    }
    bool LoadOwnState(const std::vector<uint8_t>& data) override
    {
        const Labeled label(*this, "a saved sound");
        return Call("loading a state", false, [&] { return m_inner->LoadOwnState(data); });
    }
    bool SavePreset(std::vector<uint8_t>& out, std::string& extension) override
    {
        return Call("saving a preset", false, [&] { return m_inner->SavePreset(out, extension); });
    }
    bool LoadPresetFile(const std::string& utf8Path, std::string& error) override
    {
        const Labeled label(*this, std::filesystem::u8path(utf8Path).filename().u8string());
        const bool ok = Call("loading a preset", false, [&] { return m_inner->LoadPresetFile(utf8Path, error); });
        if (m_crashed) error = CrashReport();
        else m_presetRoute = m_inner->PresetRoute();
        return ok;
    }

    void Idle() override { Do("its main-thread work", [&] { m_inner->Idle(); }); }

    std::vector<ParamInfo> Params() override
    {
        return Call("listing its parameters", std::vector<ParamInfo>{}, [&] { return m_inner->Params(); });
    }
    bool GetParamValue(uint32_t id, double& value) override
    {
        return Call("reading a parameter", false, [&] { return m_inner->GetParamValue(id, value); });
    }
    bool ParamToText(uint32_t id, double value, std::string& out) override
    {
        return Call("showing a parameter", false, [&] { return m_inner->ParamToText(id, value, out); });
    }
    bool ParamFromText(uint32_t id, const std::string& text, double& value) override
    {
        return Call("reading a parameter's text", false, [&] { return m_inner->ParamFromText(id, text, value); });
    }
    void FlushParams(const ParamChange* changes, uint32_t count, EditSink& edits) override
    {
        Do("taking parameter changes", [&] { m_inner->FlushParams(changes, count, edits); });
    }
    bool WantsFlush() override { return !m_crashed && m_inner->WantsFlush(); }

    bool HasEditor() override { return Call("checking its editor", false, [&] { return m_inner->HasEditor(); }); }
    bool OpenEditor(void* parent, uint32_t& width, uint32_t& height) override
    {
        return Call("opening its editor", false, [&] { return m_inner->OpenEditor(parent, width, height); });
    }
    void CloseEditor() override { Do("closing its editor", [&] { m_inner->CloseEditor(); }); }
    bool EditorOpen() const override { return !m_crashed && m_inner->EditorOpen(); }
    bool ResizeEditor(uint32_t& width, uint32_t& height) override
    {
        return Call("resizing its editor", false, [&] { return m_inner->ResizeEditor(width, height); });
    }
    bool EditorResizable() override { return Call("checking its editor", false, [&] { return m_inner->EditorResizable(); }); }

    void StartProcessing() override { Do("starting audio", [&] { m_inner->StartProcessing(); }); }
    void StopProcessing() override { Do("stopping audio", [&] { m_inner->StopProcessing(); }); }
    void Process(const ProcessBlock& block) override
    {
        if (!Do("processing audio", [&] { m_inner->Process(block); }))
            for (float* ch : block.out)
                if (ch)
                    for (uint32_t i = 0; i < block.frames; ++i) ch[i] = 0.0f;
    }

private:
    /// Runs f unless the plugin crashed before; false when it did (now or then).
    template <class F>
    bool Do(const char* what, F&& f)
    {
        if (m_crashed) return false;
        const std::string broke = Guarded(f);
        if (broke.empty()) return true;
        Fail(what, broke);
        return false;
    }

    template <class R, class F>
    R Call(const char* what, R fallback, F&& f)
    {
        R result = fallback;
        Do(what, [&] { result = f(); });
        return m_crashed ? fallback : result;
    }

    void Fail(const char* what, const std::string& kind)
    {
        {
            std::lock_guard<std::mutex> lock(m_reportMutex);
            m_report = m_desc.name + " crashed while " + what + " (" + kind + "); Chameleon stopped it. Load it again to go on.";
        }
        m_crashed = true;
    }

    std::unique_ptr<HostedPlugin> m_inner;
    std::atomic<bool> m_crashed{false};
    mutable std::mutex m_reportMutex;
    std::string m_report;
};
} // namespace

std::unique_ptr<HostedPlugin> LoadGuarded(const PluginDesc& desc, std::string& error,
                                          std::unique_ptr<HostedPlugin> (*load)(const PluginDesc&, std::string&))
{
    std::unique_ptr<HostedPlugin> plugin;
    auto make = [&] { plugin = load(desc, error); };
    const std::string broke = Guarded(make);
    if (!broke.empty())
    {
        (void)plugin.release(); // half made: left as it is
        error = desc.name + " crashed while loading (" + broke + ")";
        return nullptr;
    }
    if (!plugin) return plugin;
    return std::make_unique<GuardedPlugin>(std::move(plugin));
}

} // namespace scc::host
