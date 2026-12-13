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

bool PreviewJob::Start(const host::PluginDesc& desc, const std::string& presetPath, const std::string& phrase, int root, int rate,
                       std::string& error)
{
    if (Running())
    {
        error = "a preview is being rendered already";
        return false;
    }
    m_result.reset();
    m_render = {};
    m_finished = false;
    m_cancel = false;
    m_phrase = host::IsPreviewPhrase(phrase) ? phrase : "arp-chord";
    m_root = root;
    m_rate = rate >= 8000 ? rate : kRate;

    auto plugin = host::LoadPlugin(desc, error);
    if (!plugin) return false;
    if (!plugin->Activate(m_rate, 1, kBlock))
    {
        error = "the synth would not start a second time for the preview";
        return false;
    }
    std::string presetError;
    if (!plugin->LoadPresetFile(presetPath, presetError))
    {
        plugin->Deactivate();
        error = "the synth did not take the saved preset back" + (presetError.empty() ? std::string() : ": " + presetError);
        return false;
    }
    m_plugin = std::move(plugin);
    m_thread = std::thread([this] {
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
        if (!m_cancel) m_render = host::RenderPhrase(p, m_phrase, m_root, m_rate, kBlock, {}, &m_cancel);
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
    Finish();
}

void PreviewJob::Cancel() { m_cancel = true; }

void PreviewJob::Finish()
{
    if (m_thread.joinable()) m_thread.join();
    m_plugin->Deactivate();
    m_plugin.reset();
    Result res;
    if (m_cancel)
        res.error = "cancelled";
    else
    {
        res.seconds = double(m_render.l.size()) / m_rate;
        res.silent = m_render.peak < host::kPreviewSilentPeak;
        if (!res.silent) res.wav = host::WavFloat32(m_render.l, m_render.r, m_rate);
    }
    m_render = {};
    m_result = std::move(res);
}

std::optional<PreviewJob::Result> PreviewJob::Take()
{
    auto r = std::move(m_result);
    m_result.reset();
    return r;
}

} // namespace scc
