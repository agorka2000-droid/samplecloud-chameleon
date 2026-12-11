// state_layers_test: SplitState / JoinState on the layouts of JUCE VST3 builds (as Vital and Odin 2
// save them) and VstPresetComponentState on a .vstpreset. Exit code 0 when all pass.

#include "host/state_layers.h"

#include <cstdio>
#include <string>
#include <vector>

namespace
{

int g_failed = 0;
using Bytes = std::vector<uint8_t>;

Bytes Str(const std::string& s) { return Bytes(s.begin(), s.end()); }
void Add(Bytes& b, const Bytes& more) { b.insert(b.end(), more.begin(), more.end()); }
void Be32(Bytes& b, uint32_t v)
{
    for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (24 - 8 * i)));
}
void Le32(Bytes& b, uint32_t v)
{
    for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
void Le64(Bytes& b, uint64_t v)
{
    for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
}

/// JUCE's private data: an int64 0, the data, its size, the marker
Bytes JuceTail(const Bytes& data)
{
    Bytes t;
    Le64(t, 0);
    Add(t, data);
    Le64(t, data.size());
    Add(t, Str("JUCEPrivateData"));
    return t;
}

/// "VstW" and a VST2 bank chunk around chunk, as a JUCE build that replaces a VST2 plugin saves it
Bytes VstwBank(const Bytes& chunk)
{
    Bytes b = Str("VstW");
    Be32(b, 8);
    Be32(b, 1);
    Be32(b, 0);
    Add(b, Str("CcnK"));
    Be32(b, uint32_t(152 + chunk.size()));
    Add(b, Str("FBCh"));
    Be32(b, 2);
    Add(b, Str("Vita"));
    Be32(b, 1);
    Be32(b, 1);
    b.resize(b.size() + 128, 0);
    Be32(b, uint32_t(chunk.size()));
    Add(b, chunk);
    return b;
}

void Expect(const char* what, bool ok)
{
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failed;
}

} // namespace

int main()
{
    using namespace scc::host;

    // Odin 2: the state, then JUCE's private data (the bypass)
    {
        const Bytes core = Str("VC2!\x05\0\0\0<a/>"), other = Str("VC2!\x07\0\0\0<abc/>");
        Bytes state = core;
        Add(state, JuceTail(Str("bypass tree")));
        const StateLayers l = SplitState(state);
        Expect("odin: core", l.core == core);
        Expect("odin: no head", l.head.empty());
        Bytes want = other;
        Add(want, JuceTail(Str("bypass tree")));
        Expect("odin: join", JoinState(l, other) == want);
    }
    // Vital: "VstW", a bank whose chunk is the state and JUCE's private data (no bypass tree)
    {
        const Bytes core = Str("{\"preset_name\":\"A\"}"), other = Str("{\"preset_name\":\"Longer name\"}");
        Bytes chunk = core;
        Add(chunk, JuceTail({}));
        const StateLayers l = SplitState(VstwBank(chunk));
        Expect("vital: core", l.core == core);
        Expect("vital: layered", l.Layered() && l.vst2Chunk);
        Bytes otherChunk = other;
        Add(otherChunk, JuceTail({}));
        Expect("vital: join", JoinState(l, other) == VstwBank(otherChunk));
        Expect("vital: join and split", SplitState(JoinState(l, other)).core == other);
    }
    // a CLAP state or a non-JUCE one: all core
    {
        const Bytes s = Str("plain state, no layers");
        const StateLayers l = SplitState(s);
        Expect("plain: core", l.core == s && !l.Layered());
        Expect("plain: join", JoinState(l, Str("x")) == Str("x"));
        Bytes zeros(40, 0);
        Expect("zeros: core", SplitState(zeros).core == zeros);
    }
    // a .vstpreset: header, the component state, the chunk list
    {
        const Bytes comp = Str("component state");
        Bytes f = Str("VST3");
        Le32(f, 1);
        Add(f, Str(std::string(32, 'A')));
        Le64(f, 48 + comp.size() + 4);
        Add(f, comp);
        Add(f, Str("cont"));
        Add(f, Str("List"));
        Le32(f, 2);
        Add(f, Str("Cont"));
        Le64(f, 48 + comp.size());
        Le64(f, 4);
        Add(f, Str("Comp"));
        Le64(f, 48);
        Le64(f, comp.size());
        Bytes got;
        Expect("vstpreset: comp", VstPresetComponentState(f, got) && got == comp);
        Expect("vstpreset: not one", !VstPresetComponentState(Str("not a preset at all, but long enough for a header....."), got));
    }

    if (g_failed) return 1;
    std::printf("state_layers: all passed\n");
    return 0;
}
