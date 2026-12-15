// The plugin's requests to its CLAP host, in one place, with the hosts that crash on some of them.
//
// The same file is in every SampleCloud CLAP plugin (Player, Beats, Chameleon, OMultiFX5): change it
// in all of them together.
//
// SAVIHost (1.44, September 2026 build) puts request_callback, request_process, request_restart,
// params rescan, latency changed and (while it is not processing) params request_flush in a queue.
// After the plugin's next process() it passes them on to its main window through AfxGetMainWnd(),
// which is null on an audio thread MFC did not start (an ASIO driver's): an access violation at
// SAVIHost.exe+0x2ED30. state.mark_dirty and the timer calls it serves at once, so they are safe.
// There HostRequests makes none of the queued requests; a host timer stands in for
// request_callback, and SAVIHost, which processes all the time, flushes parameters without a request.
#pragma once

#include <clap/clap.h>

#include <atomic>
#include <cstring>

namespace clap_host_requests
{

class HostRequests
{
public:
    /// main thread, from clap_plugin::init. `callbackTimer`: the plugin makes RequestCallback and
    /// has timer-support whose on_timer calls OnTimer; without it there is no stand-in timer.
    void Init(const clap_host* host, bool callbackTimer = true)
    {
        m_host = host;
        if (!host || !host->get_extension) return;
        m_params = static_cast<const clap_host_params*>(host->get_extension(host, CLAP_EXT_PARAMS));
        m_state = static_cast<const clap_host_state*>(host->get_extension(host, CLAP_EXT_STATE));
        m_latency = static_cast<const clap_host_latency*>(host->get_extension(host, CLAP_EXT_LATENCY));
        m_queuesRequests = host->name && std::strncmp(host->name, "SAVIHost", 8) == 0;
        if (!m_queuesRequests || !callbackTimer) return;
        m_timer = static_cast<const clap_host_timer_support*>(host->get_extension(host, CLAP_EXT_TIMER_SUPPORT));
        if (!m_timer || !m_timer->register_timer || !m_timer->unregister_timer ||
            !m_timer->register_timer(host, kCallbackTimerMs, &m_callbackTimer))
        {
            m_timer = nullptr; // no stand-in: the plugin's own timers have to do
            m_callbackTimer = CLAP_INVALID_ID;
        }
    }

    /// main thread, from clap_plugin::destroy: no requests after it (none of a plugin being destroyed)
    void Shutdown()
    {
        if (m_timer && m_callbackTimer != CLAP_INVALID_ID) m_timer->unregister_timer(m_host, m_callbackTimer);
        m_timer = nullptr;
        m_callbackTimer = CLAP_INVALID_ID;
        m_params = nullptr;
        m_state = nullptr;
        m_latency = nullptr;
        m_host = nullptr;
    }

    /// The host answers the requests below only through a queue that crashes it: they are not made.
    bool QueuesRequests() const { return m_queuesRequests; }

    /// From clap_plugin_timer_support::on_timer. True when the timer is HostRequests' own; then
    /// `callback` says whether to run what clap_plugin::on_main_thread runs.
    bool OnTimer(clap_id timerId, bool& callback)
    {
        callback = false;
        if (timerId == CLAP_INVALID_ID || timerId != m_callbackTimer) return false;
        callback = m_callbackWanted.exchange(false, std::memory_order_acq_rel);
        return true;
    }

    // ---- any thread

    /// clap_host::request_callback, or the next tick of the stand-in timer
    void RequestCallback()
    {
        if (m_queuesRequests)
            m_callbackWanted.store(true, std::memory_order_release);
        else if (m_host && m_host->request_callback)
            m_host->request_callback(m_host);
    }
    void RequestProcess()
    {
        if (!m_queuesRequests && m_host && m_host->request_process) m_host->request_process(m_host);
    }
    void RequestRestart()
    {
        if (!m_queuesRequests && m_host && m_host->request_restart) m_host->request_restart(m_host);
    }
    void RequestParamFlush()
    {
        if (!m_queuesRequests && m_params && m_params->request_flush) m_params->request_flush(m_host);
    }

    // ---- main thread

    void RescanParams(clap_param_rescan_flags flags)
    {
        if (!m_queuesRequests && m_params && m_params->rescan) m_params->rescan(m_host, flags);
    }
    void ClearParams(clap_id paramId, clap_param_clear_flags flags)
    {
        if (!m_queuesRequests && m_params && m_params->clear) m_params->clear(m_host, paramId, flags);
    }
    void LatencyChanged()
    {
        if (!m_queuesRequests && m_latency && m_latency->changed) m_latency->changed(m_host);
    }
    void MarkDirty()
    {
        if (m_state && m_state->mark_dirty) m_state->mark_dirty(m_host);
    }

private:
    static constexpr uint32_t kCallbackTimerMs = 30;

    const clap_host* m_host = nullptr;
    const clap_host_params* m_params = nullptr;
    const clap_host_state* m_state = nullptr;
    const clap_host_latency* m_latency = nullptr;
    const clap_host_timer_support* m_timer = nullptr;
    bool m_queuesRequests = false;
    clap_id m_callbackTimer = CLAP_INVALID_ID;
    std::atomic<bool> m_callbackWanted{false};
};

} // namespace clap_host_requests
