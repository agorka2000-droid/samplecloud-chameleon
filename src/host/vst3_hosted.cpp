// Hosting VST3 plugins with the VST3 SDK's hosting helpers.

#include "fxp.h"
#include "hosted_plugin.h"
#include "module_loader.h"
#include "preset_files.h"
#include "state_layers.h"

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/vsttypes.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"
#include "public.sdk/source/vst/hosting/processdata.h"
#include "public.sdk/source/vst/vstpresetfile.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>

namespace scc::host
{

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace
{
/// The native window type an editor attaches to on this OS.
#if SMTG_OS_WINDOWS
const FIDString kEditorPlatformType = kPlatformTypeHWND;
#elif SMTG_OS_MACOS
const FIDString kEditorPlatformType = kPlatformTypeNSView;
#else
const FIDString kEditorPlatformType = kPlatformTypeX11EmbedWindowID;
#endif


/// VST3 modules stay loaded until the process ends (see clap_hosted.cpp).
VST3::Hosting::Module::Ptr OpenVst3Module(const std::string& path, std::string& error)
{
    static std::mutex mutex;
    static std::map<std::string, VST3::Hosting::Module::Ptr> modules;
    std::lock_guard<std::mutex> lock(mutex);
    auto it = modules.find(path);
    if (it != modules.end()) return it->second;

    // One host context for every plugin of the process.
    static HostApplication* hostApp = [] {
        auto* app = new HostApplication();
        PluginContextFactory::instance().setPluginContext(app);
        return app;
    }();
    (void)hostApp;

    std::string err;
    auto module = VST3::Hosting::Module::create(path, err);
    if (!module)
    {
        error = err.empty() ? "cannot load the VST3 module" : err;
        return nullptr;
    }
    modules[path] = module;
    return module;
}

bool IsInstrument(const VST3::Hosting::ClassInfo& ci)
{
    for (const auto& s : ci.subCategories())
        if (s == "Instrument") return true;
    return false;
}

// Class ids as 32 hex digits in the canonical order ("ABCDEF01..." for JUCE plugins), the same on
// every OS: Windows keeps UIDs in COM byte order in memory, the others do not.
#if COM_COMPATIBLE
constexpr bool kComFormat = true;
#else
constexpr bool kComFormat = false;
#endif

std::string UpperHex(const VST3::UID& uid)
{
    std::string s = uid.toString(kComFormat);
    for (auto& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

/// Plain bytes as an IBStream for the plugin to read.
IPtr<MemoryStream> StreamOf(const std::vector<uint8_t>& bytes)
{
    auto s = owned(new MemoryStream());
    int32 written = 0;
    if (!bytes.empty()) s->write(const_cast<uint8_t*>(bytes.data()), int32(bytes.size()), &written);
    s->seek(0, IBStream::kIBSeekSet, nullptr);
    return s;
}

// VST3 strings are UTF-16 (String128).
std::string Utf8(const TChar* s)
{
    std::string out;
    for (size_t i = 0; s && s[i]; ++i)
    {
        uint32_t c = uint16_t(s[i]);
        if (c >= 0xD800 && c < 0xDC00 && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (uint16_t(s[++i]) - 0xDC00);
        if (c < 0x80)
            out += char(c);
        else if (c < 0x800)
            out += char(0xC0 | (c >> 6)), out += char(0x80 | (c & 0x3F));
        else if (c < 0x10000)
            out += char(0xE0 | (c >> 12)), out += char(0x80 | ((c >> 6) & 0x3F)), out += char(0x80 | (c & 0x3F));
        else
            out += char(0xF0 | (c >> 18)), out += char(0x80 | ((c >> 12) & 0x3F)), out += char(0x80 | ((c >> 6) & 0x3F)), out += char(0x80 | (c & 0x3F));
    }
    return out;
}

void Utf16(const std::string& in, String128 out)
{
    size_t o = 0;
    for (size_t i = 0; i < in.size() && o + 2 < 128;)
    {
        const auto b = uint8_t(in[i]);
        uint32_t c = b;
        int extra = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
        if (extra) c = b & (0x3F >> extra);
        ++i;
        for (; extra > 0 && i < in.size(); --extra, ++i) c = (c << 6) | (uint8_t(in[i]) & 0x3F);
        if (c >= 0x10000)
        {
            c -= 0x10000;
            out[o++] = TChar(0xD800 + (c >> 10));
            out[o++] = TChar(0xDC00 + (c & 0x3FF));
        }
        else
            out[o++] = TChar(c);
    }
    out[o] = 0;
}

class Vst3Hosted;

class ComponentHandler final : public IComponentHandler
{
public:
    explicit ComponentHandler(Vst3Hosted& owner) : m_owner(owner) {}
    tresult PLUGIN_API beginEdit(ParamID id) override;
    tresult PLUGIN_API performEdit(ParamID id, ParamValue value) override;
    tresult PLUGIN_API endEdit(ParamID id) override;
    tresult PLUGIN_API restartComponent(int32 flags) override;
    tresult PLUGIN_API queryInterface(const TUID queryIid, void** obj) override
    {
        QUERY_INTERFACE(queryIid, obj, FUnknown::iid, IComponentHandler)
        QUERY_INTERFACE(queryIid, obj, IComponentHandler::iid, IComponentHandler)
        *obj = nullptr;
        return kNoInterface;
    }
    // Owned by Vst3Hosted, which outlives every plugin reference to it.
    uint32 PLUGIN_API addRef() override { return 1; }
    uint32 PLUGIN_API release() override { return 1; }

private:
    Vst3Hosted& m_owner;
};

class PlugFrame final : public IPlugFrame
{
public:
    explicit PlugFrame(Vst3Hosted& owner) : m_owner(owner) {}
    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* newSize) override;
    tresult PLUGIN_API queryInterface(const TUID queryIid, void** obj) override
    {
        QUERY_INTERFACE(queryIid, obj, FUnknown::iid, IPlugFrame)
        QUERY_INTERFACE(queryIid, obj, IPlugFrame::iid, IPlugFrame)
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 PLUGIN_API addRef() override { return 1; }
    uint32 PLUGIN_API release() override { return 1; }

private:
    Vst3Hosted& m_owner;
};

class Vst3Hosted final : public HostedPlugin
{
public:
    explicit Vst3Hosted(const PluginDesc& desc) : m_handler(*this), m_frame(*this) { m_desc = desc; }

    ~Vst3Hosted() override
    {
        CloseEditor();
        Deactivate();
        if (m_controller) m_controller->setComponentHandler(nullptr);
        m_processor = nullptr;
        m_controller = nullptr;
        m_component = nullptr;
        m_provider = nullptr; // terminates and disconnects component and controller
    }

    bool Create(VST3::Hosting::Module::Ptr module, std::string& error)
    {
        m_module = module;
        const auto& factory = module->getFactory();
        const auto uid = VST3::UID::fromString(m_desc.id, kComFormat);
        if (!uid)
        {
            error = "bad VST3 class id " + m_desc.id;
            return false;
        }
        for (const auto& ci : factory.classInfos())
        {
            if (ci.ID() != *uid) continue;
            m_provider = owned(new PlugProvider(factory, ci, true));
            if (!m_provider->initialize())
            {
                error = "the plugin could not be initialized";
                m_provider = nullptr;
                return false;
            }
            break;
        }
        if (!m_provider)
        {
            error = "the module has no class " + m_desc.id;
            return false;
        }
        m_component = m_provider->getComponentPtr();
        m_controller = m_provider->getControllerPtr();
        if (!m_component)
        {
            error = "the plugin could not be created";
            return false;
        }
        m_processor = FUnknownPtr<IAudioProcessor>(m_component);
        if (!m_processor)
        {
            error = "the plugin has no audio processor";
            return false;
        }
        if (m_controller) m_controller->setComponentHandler(&m_handler);
        m_uid = *uid;
        return true;
    }

    // ---- main thread ----

    bool Activate(double sampleRate, uint32_t /*minFrames*/, uint32_t maxFrames) override
    {
        if (m_active) return true;
        m_maxFrames = std::max<uint32_t>(maxFrames, 1);
        m_sampleRate = sampleRate;

        // stereo out (and in, for plugins that have one), main buses on, the rest off
        SpeakerArrangement stereo = SpeakerArr::kStereo;
        const int32 nIn = m_component->getBusCount(kAudio, kInput);
        const int32 nOut = m_component->getBusCount(kAudio, kOutput);
        std::vector<SpeakerArrangement> ins(size_t(std::max(nIn, 0)), stereo), outs(size_t(std::max(nOut, 0)), stereo);
        m_processor->setBusArrangements(ins.data(), nIn, outs.data(), nOut);
        for (int32 i = 0; i < nOut; ++i) m_component->activateBus(kAudio, kOutput, i, i == 0);
        for (int32 i = 0; i < nIn; ++i) m_component->activateBus(kAudio, kInput, i, i == 0);
        if (m_component->getBusCount(kEvent, kInput) > 0) m_component->activateBus(kEvent, kInput, 0, true);

        ProcessSetup setup{kRealtime, kSample32, int32(m_maxFrames), sampleRate};
        if (m_processor->setupProcessing(setup) != kResultOk) return false;
        if (m_component->setActive(true) != kResultOk) return false;

        m_data.prepare(*m_component, int32(m_maxFrames), kSample32);
        m_events = std::make_unique<EventList>(4096);
        const int32 paramCount = m_controller ? m_controller->getParameterCount() : 0;
        m_inParams.setMaxParameters(std::max(paramCount, 1) + 130);
        m_outParams.setMaxParameters(std::max(paramCount, 1));
        m_guiChanges.setMaxParameters(std::max(paramCount, 1));
        BuildMidiMap();
        m_active = true;
        return true;
    }

    void Deactivate() override
    {
        if (!m_active) return;
        m_component->setActive(false);
        m_data.unprepare();
        m_active = false;
    }

    bool IsActive() const override { return m_active; }

    uint32_t Latency() override { return m_active ? m_processor->getLatencySamples() : 0; }

    bool SaveState(std::vector<uint8_t>& out) override
    {
        out.clear();
        auto comp = owned(new MemoryStream());
        auto ctrl = owned(new MemoryStream());
        if (m_component->getState(comp) != kResultOk) return false;
        if (m_controller) m_controller->getState(ctrl);
        // "SCV3", component size, component, controller size, controller (little endian sizes)
        auto put32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i)));
        };
        out.insert(out.end(), {'S', 'C', 'V', '3'});
        put32(uint32_t(comp->getSize()));
        out.insert(out.end(), comp->getData(), comp->getData() + comp->getSize());
        put32(uint32_t(ctrl->getSize()));
        out.insert(out.end(), ctrl->getData(), ctrl->getData() + ctrl->getSize());
        return true;
    }

    bool LoadState(const std::vector<uint8_t>& data) override
    {
        auto get32 = [&](size_t at) {
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i) v |= uint32_t(data[at + size_t(i)]) << (8 * i);
            return v;
        };
        if (data.size() < 12 || std::memcmp(data.data(), "SCV3", 4) != 0) return false;
        const uint32_t compSize = get32(4);
        if (compSize > data.size() - 12) return false;
        const std::vector<uint8_t> comp(data.begin() + 8, data.begin() + 8 + compSize);
        const size_t ctrlAt = 8 + size_t(compSize);
        const uint32_t ctrlSize = get32(ctrlAt);
        if (ctrlSize > data.size() - ctrlAt - 4) return false;
        const std::vector<uint8_t> ctrl(data.begin() + ctrlAt + 4, data.begin() + ctrlAt + 4 + ctrlSize);
        return SetComponentState(comp, ctrlSize ? &ctrl : nullptr);
    }

    bool SaveOwnState(std::vector<uint8_t>& out) override
    {
        auto comp = owned(new MemoryStream());
        if (m_component->getState(comp) != kResultOk) return false;
        const auto* p = reinterpret_cast<const uint8_t*>(comp->getData());
        out = SplitState(std::vector<uint8_t>(p, p + comp->getSize())).core;
        return true;
    }

    bool LoadOwnState(const std::vector<uint8_t>& data) override { return SetOwnState(data); }

    bool SavePreset(std::vector<uint8_t>& out, std::string& extension) override
    {
        auto s = owned(new MemoryStream());
        if (!PresetFile::savePreset(s, FUID::fromTUID(m_uid.data()), m_component, m_controller)) return false;
        out.assign(reinterpret_cast<const uint8_t*>(s->getData()), reinterpret_cast<const uint8_t*>(s->getData()) + s->getSize());
        extension = ".vstpreset";
        return !out.empty();
    }

    bool LoadPresetFile(const std::string& path, std::string& error) override
    {
        std::vector<uint8_t> bytes, state;
        if (!ReadFile(path, bytes))
        {
            error = "cannot read the preset file";
            return false;
        }
        const PresetKind kind = PresetKindOf(path);
        m_presetRoute = kind == PresetKind::VstPreset ? "vstpreset" : "state";
        if (kind == PresetKind::VstPreset)
        {
            auto s = StreamOf(bytes);
            if (PresetFile::loadPreset(s, FUID::fromTUID(m_uid.data()), m_component, m_controller)) return true;
            error = "the plugin did not accept the .vstpreset";
            return false;
        }
        // A VST2 chunk or a CLAP build's state is the synth's own state, as most frameworks' VST3
        // builds (JUCE) keep it inside theirs.
        if (!PresetToState(kind, bytes, state, error)) return false;
        if (SetOwnState(state)) return true;
        error = "the plugin did not accept the preset";
        return false;
    }

    void Idle() override
    {
        // the editor follows what the host automates (a VST3 host sets the controller itself)
        ParamChange c;
        while (m_toController.Pop(c))
            if (m_controller) m_controller->setParamNormalized(c.id, c.value);
    }

    // ---- parameters ----

    std::vector<ParamInfo> Params() override
    {
        std::vector<ParamInfo> out;
        if (!m_controller) return out;
        const int32 n = m_controller->getParameterCount();
        for (int32 i = 0; i < n; ++i)
        {
            ParameterInfo info{};
            if (m_controller->getParameterInfo(i, info) != kResultOk) continue;
            if (!(info.flags & ParameterInfo::kCanAutomate) || (info.flags & (ParameterInfo::kIsReadOnly | ParameterInfo::kIsHidden))) continue;
            ParamInfo p;
            p.id = info.id;
            p.name = Utf8(info.title);
            p.def = info.defaultNormalizedValue;
            // the choices it lists; a VST3 synth rounds the normalized values it gets itself (not whole)
            p.steps = uint32_t(std::max<int32>(info.stepCount, 0));
            out.push_back(std::move(p));
        }
        return out;
    }

    bool GetParamValue(uint32_t id, double& value) override
    {
        if (!m_controller) return false;
        value = m_controller->getParamNormalized(id);
        return true;
    }

    bool ParamToText(uint32_t id, double value, std::string& out) override
    {
        String128 text{};
        if (!m_controller || m_controller->getParamStringByValue(id, value, text) != kResultOk) return false;
        out = Utf8(text);
        return true;
    }

    bool ParamFromText(uint32_t id, const std::string& textIn, double& value) override
    {
        String128 text{};
        Utf16(textIn, text);
        ParamValue v = 0;
        if (!m_controller || m_controller->getParamValueByString(id, text, v) != kResultOk) return false;
        value = v;
        return true;
    }

    void FlushParams(const ParamChange* changes, uint32_t count, EditSink& edits) override
    {
        // the processor gets them with its next block, the editor on the main thread
        for (uint32_t i = 0; i < count; ++i)
        {
            m_flushChanges.Push(changes[i]);
            m_toController.Push(changes[i]);
        }
        ParamEdit e;
        while (m_uiEdits.Pop(e)) edits.Push(e);
    }

    bool WantsFlush() override { return !m_uiEdits.Empty(); }

    // ---- editor ----

    bool HasEditor() override
    {
        if (!m_controller) return false;
        if (m_view) return true;
        IPtr<IPlugView> v = owned(m_controller->createView(ViewType::kEditor));
        return v && v->isPlatformTypeSupported(kEditorPlatformType) == kResultTrue;
    }

    bool OpenEditor(void* parent, uint32_t& width, uint32_t& height) override
    {
        CloseEditor();
        if (!m_controller) return false;
        m_view = owned(m_controller->createView(ViewType::kEditor));
        if (!m_view || m_view->isPlatformTypeSupported(kEditorPlatformType) != kResultTrue)
        {
            m_view = nullptr;
            return false;
        }
        m_view->setFrame(&m_frame);
        if (m_view->attached(parent, kEditorPlatformType) != kResultOk)
        {
            m_view->setFrame(nullptr);
            m_view = nullptr;
            return false;
        }
        ViewRect r{};
        if (m_view->getSize(&r) == kResultOk && r.getWidth() > 0 && r.getHeight() > 0)
        {
            width = uint32_t(r.getWidth());
            height = uint32_t(r.getHeight());
        }
        else
            width = 800, height = 500;
        return true;
    }

    void CloseEditor() override
    {
        if (!m_view) return;
        m_view->removed();
        m_view->setFrame(nullptr);
        m_view = nullptr;
    }

    bool EditorOpen() const override { return bool(m_view); }

    bool EditorResizable() override { return m_view && m_view->canResize() == kResultTrue; }

    bool ResizeEditor(uint32_t& width, uint32_t& height) override
    {
        if (!m_view || m_view->canResize() != kResultTrue) return false;
        ViewRect r(0, 0, int32(width), int32(height));
        m_view->checkSizeConstraint(&r);
        width = uint32_t(r.getWidth());
        height = uint32_t(r.getHeight());
        return m_view->onSize(&r) == kResultOk;
    }

    // ---- audio thread ----

    void StartProcessing() override
    {
        if (!m_processing && m_active)
        {
            m_processor->setProcessing(true);
            m_processing = true;
        }
    }

    void StopProcessing() override
    {
        if (m_processing) m_processor->setProcessing(false);
        m_processing = false;
    }

    void Process(const ProcessBlock& b) override
    {
        const uint32_t frames = std::min(b.frames, m_maxFrames);
        if (!m_processing || frames == 0 || m_data.numOutputs == 0)
        {
            Silence(b);
            return;
        }
        for (int32 i = 0; i < m_data.numInputs; ++i)
            for (int32 c = 0; c < m_data.inputs[i].numChannels; ++c)
                if (m_data.inputs[i].channelBuffers32[c]) std::fill(m_data.inputs[i].channelBuffers32[c], m_data.inputs[i].channelBuffers32[c] + frames, 0.0f);

        m_events->clear();
        m_inParams.clearQueue();
        m_outParams.clearQueue();
        m_guiChanges.transferChangesTo(m_inParams);
        for (ParamChange c; m_flushChanges.Pop(c);) AddParam(c.id, 0, c.value);
        for (uint32_t i = 0; i < b.paramCount; ++i)
        {
            const ParamChange& c = b.params[i];
            if (c.time >= frames) continue;
            AddParam(c.id, c.time, c.value);
            m_toController.Push(c);
        }
        for (uint32_t i = 0; i < b.eventCount; ++i) AddMidi(b.events[i], frames);

        ProcessContext ctx{};
        ctx.sampleRate = m_sampleRate;
        ctx.projectTimeSamples = b.transport.samplePos;
        if (b.transport.valid)
        {
            ctx.state = ProcessContext::kTempoValid | ProcessContext::kTimeSigValid | ProcessContext::kProjectTimeMusicValid |
                        ProcessContext::kBarPositionValid;
            if (b.transport.playing) ctx.state |= ProcessContext::kPlaying;
            if (b.transport.recording) ctx.state |= ProcessContext::kRecording;
            if (b.transport.looping) ctx.state |= ProcessContext::kCycleActive | ProcessContext::kCycleValid;
            ctx.tempo = b.transport.tempo;
            ctx.projectTimeMusic = b.transport.songPosBeats;
            ctx.barPositionMusic = b.transport.barStartBeats;
            ctx.cycleStartMusic = b.transport.loopStartBeats;
            ctx.cycleEndMusic = b.transport.loopEndBeats;
            ctx.timeSigNumerator = b.transport.timeSigNum;
            ctx.timeSigDenominator = b.transport.timeSigDenom;
        }
        m_data.numSamples = int32(frames);
        m_data.processContext = &ctx;
        m_data.inputEvents = m_events.get();
        m_data.inputParameterChanges = &m_inParams;
        m_data.outputParameterChanges = &m_outParams;
        if (m_processor->process(m_data) != kResultOk)
        {
            Silence(b);
            return;
        }
        if (b.edits)
        {
            // what the editor did, then values the processor itself reports (the last point of each)
            for (ParamEdit e; m_uiEdits.Pop(e);) b.edits->Push(e);
            for (int32 i = 0; i < m_outParams.getParameterCount(); ++i)
            {
                IParamValueQueue* q = m_outParams.getParameterData(i);
                ParamValue v = 0;
                int32 offset = 0;
                if (q && q->getPointCount() > 0 && q->getPoint(q->getPointCount() - 1, offset, v) == kResultOk)
                    b.edits->Push({ParamEdit::Value, q->getParameterId(), v});
            }
        }
        const AudioBusBuffers& out = m_data.outputs[0];
        for (int c = 0; c < 2; ++c)
        {
            if (!b.out[c]) continue;
            const float* src = out.numChannels > 0 ? out.channelBuffers32[std::min<int32>(c, out.numChannels - 1)] : nullptr;
            if (src)
                std::memcpy(b.out[c], src, sizeof(float) * frames);
            else
                std::fill(b.out[c], b.out[c] + frames, 0.0f);
            if (frames < b.frames) std::fill(b.out[c] + frames, b.out[c] + b.frames, 0.0f);
        }
    }

    // ---- from the plugin ----

    void OnPerformEdit(ParamID id, ParamValue value)
    {
        m_guiChanges.addChange(id, value, 0);
        m_uiEdits.Push({ParamEdit::Value, id, value});
        if (onStateDirty) onStateDirty();
    }

    void OnGesture(ParamID id, bool begin) { m_uiEdits.Push({begin ? ParamEdit::Begin : ParamEdit::End, id, 0.0}); }

    void OnRestart(int32 flags)
    {
        if ((flags & (kLatencyChanged | kIoChanged | kReloadComponent)) && onRestartRequested) onRestartRequested();
        if ((flags & kParamValuesChanged) && onStateDirty) onStateDirty();
        if ((flags & (kParamValuesChanged | kParamTitlesChanged)) && onParamsChanged) onParamsChanged((flags & kParamTitlesChanged) != 0);
    }

    void OnResizeView(IPlugView* view, ViewRect* r)
    {
        if (!r) return;
        if (onEditorResize) onEditorResize(uint32_t(r->getWidth()), uint32_t(r->getHeight()));
        if (view) view->onSize(r);
    }

private:
    static void Silence(const ProcessBlock& b)
    {
        for (int c = 0; c < 2; ++c)
            if (b.out[c]) std::fill(b.out[c], b.out[c] + b.frames, 0.0f);
    }

    /// The synth's own state, with the layers this build puts around it (state_layers.h): the ones its
    /// current state has. Without such layers, or when the plugin refuses the result, the state as is.
    bool SetOwnState(const std::vector<uint8_t>& state)
    {
        auto now = owned(new MemoryStream());
        if (m_component->getState(now) == kResultOk && now->getSize() > 0)
        {
            const auto* p = reinterpret_cast<const uint8_t*>(now->getData());
            const StateLayers like = SplitState(std::vector<uint8_t>(p, p + now->getSize()));
            if (like.Layered() && SetComponentState(JoinState(like, SplitState(state).core), nullptr)) return true;
        }
        return SetComponentState(state, nullptr);
    }

    bool SetComponentState(const std::vector<uint8_t>& comp, const std::vector<uint8_t>* ctrl)
    {
        auto s = StreamOf(comp);
        if (m_component->setState(s) != kResultOk) return false;
        if (m_controller)
        {
            auto s2 = StreamOf(comp);
            m_controller->setComponentState(s2);
            if (ctrl)
            {
                auto s3 = StreamOf(*ctrl);
                m_controller->setState(s3);
            }
        }
        return true;
    }

    void BuildMidiMap()
    {
        for (auto& row : m_midiMap) row.fill(kNoParamId);
        FUnknownPtr<IMidiMapping> mapping(m_controller);
        if (!mapping) return;
        for (int16 ch = 0; ch < 16; ++ch)
            for (int16 cc = 0; cc < 130; ++cc)
            {
                ParamID id = kNoParamId;
                if (mapping->getMidiControllerAssignment(0, ch, CtrlNumber(cc), id) == kResultTrue) m_midiMap[size_t(ch)][size_t(cc)] = id;
            }
    }

    void AddParam(ParamID id, uint32_t time, ParamValue value)
    {
        if (id == kNoParamId) return;
        int32 index = 0;
        if (IParamValueQueue* q = m_inParams.addParameterData(id, index)) q->addPoint(int32(time), value, index);
    }

    void AddMidi(const MidiEvent& e, uint32_t frames)
    {
        if (e.time >= frames) return;
        const uint8_t status = e.data[0] & 0xF0, ch = e.data[0] & 0x0F;
        Event ev{};
        ev.busIndex = 0;
        ev.sampleOffset = int32(e.time);
        switch (status)
        {
        case 0x90:
            if (e.data[2] > 0)
            {
                ev.type = Event::kNoteOnEvent;
                ev.noteOn.channel = ch;
                ev.noteOn.pitch = e.data[1];
                ev.noteOn.velocity = e.data[2] / 127.0f;
                ev.noteOn.noteId = -1;
                m_events->addEvent(ev);
                return;
            }
            [[fallthrough]];
        case 0x80:
            ev.type = Event::kNoteOffEvent;
            ev.noteOff.channel = ch;
            ev.noteOff.pitch = e.data[1];
            ev.noteOff.velocity = e.data[2] / 127.0f;
            ev.noteOff.noteId = -1;
            m_events->addEvent(ev);
            return;
        case 0xA0:
            ev.type = Event::kPolyPressureEvent;
            ev.polyPressure.channel = ch;
            ev.polyPressure.pitch = e.data[1];
            ev.polyPressure.pressure = e.data[2] / 127.0f;
            ev.polyPressure.noteId = -1;
            m_events->addEvent(ev);
            return;
        case 0xB0: AddParam(m_midiMap[ch][e.data[1] & 0x7F], e.time, e.data[2] / 127.0); return;
        case 0xD0: AddParam(m_midiMap[ch][kAfterTouch], e.time, e.data[1] / 127.0); return;
        case 0xE0: AddParam(m_midiMap[ch][kPitchBend], e.time, ((e.data[2] << 7) | e.data[1]) / 16383.0); return;
        default: return;
        }
    }

    ComponentHandler m_handler;
    PlugFrame m_frame;
    VST3::Hosting::Module::Ptr m_module;
    VST3::UID m_uid;
    IPtr<PlugProvider> m_provider;
    IPtr<IComponent> m_component;
    IPtr<IEditController> m_controller;
    IPtr<IAudioProcessor> m_processor;
    IPtr<IPlugView> m_view;

    bool m_active = false;
    bool m_processing = false;
    uint32_t m_maxFrames = 0;
    double m_sampleRate = 44100.0;
    HostProcessData m_data;
    std::unique_ptr<EventList> m_events;
    ParameterChanges m_inParams, m_outParams;
    ParameterChangeTransfer m_guiChanges;
    SpscQueue<ParamEdit, 4096> m_uiEdits;        ///< editor thread -> Process / FlushParams
    SpscQueue<ParamChange, 4096> m_flushChanges; ///< FlushParams -> the next Process
    SpscQueue<ParamChange, 4096> m_toController; ///< Process / FlushParams -> Idle
    std::array<std::array<ParamID, 130>, 16> m_midiMap{};
};

tresult PLUGIN_API ComponentHandler::beginEdit(ParamID id)
{
    m_owner.OnGesture(id, true);
    return kResultOk;
}

tresult PLUGIN_API ComponentHandler::endEdit(ParamID id)
{
    m_owner.OnGesture(id, false);
    return kResultOk;
}

tresult PLUGIN_API ComponentHandler::performEdit(ParamID id, ParamValue value)
{
    m_owner.OnPerformEdit(id, value);
    return kResultOk;
}

tresult PLUGIN_API ComponentHandler::restartComponent(int32 flags)
{
    m_owner.OnRestart(flags);
    return kResultOk;
}

tresult PLUGIN_API PlugFrame::resizeView(IPlugView* view, ViewRect* newSize)
{
    m_owner.OnResizeView(view, newSize);
    return kResultTrue;
}

} // namespace

std::unique_ptr<HostedPlugin> LoadVst3Plugin(const PluginDesc& desc, std::string& error)
{
    auto module = OpenVst3Module(desc.path, error);
    if (!module) return nullptr;
    auto p = std::make_unique<Vst3Hosted>(desc);
    if (!p->Create(module, error)) return nullptr;
    return p;
}

std::vector<PluginDesc> DescribeVst3Module(const std::string& path, std::string& error)
{
    std::vector<PluginDesc> out;
    auto module = OpenVst3Module(path, error);
    if (!module) return out;
    const auto& factory = module->getFactory();
    const std::string factoryVendor = factory.info().vendor();
    for (const auto& ci : factory.classInfos())
    {
        if (ci.category() != kVstAudioEffectClass) continue;
        PluginDesc d;
        d.format = Format::Vst3;
        d.path = path;
        d.id = UpperHex(ci.ID());
        d.name = ci.name();
        d.vendor = ci.vendor().empty() ? factoryVendor : ci.vendor();
        d.version = ci.version();
        d.url = factory.info().url();
        for (const auto& s : ci.subCategories()) d.features.push_back(s);
        d.instrument = IsInstrument(ci);
        out.push_back(std::move(d));
    }
    return out;
}

} // namespace scc::host
