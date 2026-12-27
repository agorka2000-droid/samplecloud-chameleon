#include "preview_job.h"

#include <chrono>

namespace scc
{

PreviewJob::~PreviewJob()
{
    Cancel();
    if (m_thread.joinable()) m_thread.join();
    if (m_plugin)
    {
        m_plugin->Deactivate();
        m_plugin.reset();
    }
}

bool PreviewJob::Start(const host::PluginDesc& desc, const std::string& presetPath, std::vector<Spec> specs, int rate, std::string& error)
{
    if (Running())
    {
        error = "a preview is being rendered already";
        return false;
    }
    if (specs.empty())
    {
        error = "nothing to render";
        return false;
    }
    m_result.reset();
    m_done.clear();
    m_cancel = false;
    m_desc = desc;
    m_presetPath = presetPath;
    m_specs = std::move(specs);
    for (auto& s : m_specs)
        if (s.notes.empty() && !host::IsPreviewPhrase(s.phrase)) s.phrase = "arp-chord";
    m_index = 0;
    m_rate = rate >= 8000 ? rate : kRate;
    return StartOne(error);
}

bool PreviewJob::StartOne(std::string& error)
{
    m_render = {};
    m_finished = false;
    auto plugin = host::LoadPlugin(m_desc, error);
    if (!plugin) return false;
    if (!plugin->Activate(m_rate, 1, kBlock))
    {
        error = "the synth would not start a second time for the preview";
        return false;
    }
    std::string presetError;
    plugin->NameNext("the preset being uploaded");
    if (!plugin->LoadPresetFile(m_presetPath, presetError))
    {
        plugin->Deactivate();
        error = "the synth did not take the saved preset back" + (presetError.empty() ? std::string() : ": " + presetError);
        return false;
    }
    m_plugin = std::move(plugin);
    const Spec spec = m_specs[m_index];
    m_thread = std::thread([this, spec] {
        auto& p = *m_plugin;
        p.StartProcessing();
        // some plugins apply a preset on their audio or message thread: a few silent blocks first
        std::vector<float> l(kBlock), r(kBlock);
        for (int i = 0; i < 20 && !m_cancel; ++i)
        {
            host::ProcessBlock b;
            b.frames = kBlock;
            b.out[0] = l.data();
            b.out[1] = r.data();
            p.Process(b);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!m_cancel)
            m_render = spec.notes.empty() ? host::RenderPhrase(p, spec.phrase, spec.root, m_rate, kBlock, {}, &m_cancel)
                                          : host::RenderNotes(p, spec.notes, m_rate, kBlock, {}, &m_cancel, spec.tailMax, spec.tempo);
        p.StopProcessing();
        m_finished = true;
    });
    return true;
}

void PreviewJob::Tick()
{
    if (!m_plugin) return;
    if (!m_finished)
    {
        m_plugin->Idle();
        return;
    }
    FinishOne();
}

void PreviewJob::Cancel() { m_cancel = true; }

void PreviewJob::FinishOne()
{
    if (m_thread.joinable()) m_thread.join();
    m_plugin->Deactivate();
    m_plugin.reset();
    if (m_cancel)
    {
        m_render = {};
        m_done.clear();
        m_result = Result{{}, "cancelled"};
        return;
    }
    Rendered done;
    done.spec = m_specs[m_index];
    done.seconds = double(m_render.l.size()) / m_rate;
    done.silent = m_render.peak < host::kPreviewSilentPeak;
    if (!done.silent) done.wav = host::WavFloat32(m_render.l, m_render.r, m_rate);
    m_render = {};
    m_done.push_back(std::move(done));
    // the next render from a fresh instance; one that cannot start is left out, the preview stays
    while (++m_index < m_specs.size())
    {
        std::string error;
        if (StartOne(error)) return;
        Rendered failed;
        failed.spec = m_specs[m_index];
        failed.error = error;
        m_done.push_back(std::move(failed));
    }
    m_result = Result{std::move(m_done), {}};
    m_done.clear();
}

std::optional<PreviewJob::Result> PreviewJob::Take()
{
    auto r = std::move(m_result);
    m_result.reset();
    return r;
}

} // namespace scc
