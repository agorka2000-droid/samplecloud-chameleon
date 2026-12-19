// Checks of src/wrapped_text.cpp in a real Dear ImGui context without a window: the field wraps
// long text at spaces, typing into it (through ImGui's own input queue) keeps the text's spaces,
// and the lines follow the text as it grows and shrinks.

#include "wrapped_text.h"

#include <imgui.h>

#include <cstdio>
#include <cstring>
#include <string>

using namespace scc;

namespace
{
int g_failures = 0;
#define CHECK(cond)                                                                       \
    do                                                                                    \
    {                                                                                     \
        if (!(cond))                                                                      \
        {                                                                                 \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

char g_text[512];
WrappedText g_wrap;
bool g_focus = false;

// one frame with the field in a 300 px window
void Frame()
{
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(300, 200));
    ImGui::Begin("test", nullptr, ImGuiWindowFlags_NoDecoration);
    if (g_focus) ImGui::SetKeyboardFocusHere(), g_focus = false;
    WrappedTextField("##field", g_text, sizeof g_text, ImVec2(-FLT_MIN, 120), g_wrap);
    ImGui::End();
    ImGui::Render();
}

std::string Shown() { return std::string(g_wrap.buf.data()); }

size_t Count(const std::string& s, char c)
{
    size_t n = 0;
    for (char x : s) n += x == c;
    return n;
}

void Type(const char* s)
{
    for (; *s; ++s)
    {
        ImGui::GetIO().AddInputCharacter(static_cast<unsigned>(static_cast<unsigned char>(*s)));
        Frame();
    }
}

void Key(ImGuiKey key)
{
    ImGui::GetIO().AddKeyEvent(key, true);
    Frame();
    ImGui::GetIO().AddKeyEvent(key, false);
    Frame();
}
} // namespace

int main()
{
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

    // shown wrapped, kept with its spaces
    const char* text = "A wide, slowly fading pad with chorus and dotted-quarter stereo echoes. Hold C (MIDI 48) and add a fifth.";
    std::snprintf(g_text, sizeof g_text, "%s", text);
    Frame();
    CHECK(Count(Shown(), '\n') >= 2);
    CHECK(std::string(g_text) == text);
    CHECK(Shown().size() == std::strlen(text));
    for (size_t i = 0; i < Shown().size(); ++i) CHECK(Shown()[i] == text[i] || (Shown()[i] == '\n' && text[i] == ' '));

    // typing at the end, as the keyboard does: the text grows with its spaces, the lines follow
    g_focus = true;
    Frame();
    Frame();
    Key(ImGuiKey_End);
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    Key(ImGuiKey_End);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    const char* more = " The mod wheel opens the formant filter and lengthens the tail of every note.";
    Type(more);
    const std::string want = std::string(text) + more;
    CHECK(std::string(g_text) == want);
    CHECK(Count(std::string(g_text), '\n') == 0);
    CHECK(Count(Shown(), '\n') > 2);
    CHECK(g_wrap.editing);

    // a line break typed by hand stays one
    Type("\n");
    Type("Second paragraph.");
    CHECK(std::string(g_text) == want + "\nSecond paragraph.");

    // backspace through the end shrinks it back
    for (int i = 0; i < 18; ++i) Key(ImGuiKey_Backspace);
    CHECK(std::string(g_text) == want);

    // typing in the middle (after "A wide,") keeps the rest
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    Key(ImGuiKey_Home);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    for (int i = 0; i < 7; ++i) Key(ImGuiKey_RightArrow);
    Type(" very");
    CHECK(std::string(g_text) == "A wide, very" + want.substr(7));

    // the field let go: what it shows comes from the text again
    io.AddMouseButtonEvent(0, true);
    io.AddMousePosEvent(390, 290);
    Frame();
    io.AddMouseButtonEvent(0, false);
    Frame();
    Frame();
    CHECK(!g_wrap.editing);
    std::snprintf(g_text, sizeof g_text, "%s", "short");
    Frame();
    CHECK(Shown() == "short");

    ImGui::DestroyContext();
    if (g_failures) std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    else std::printf("all checks passed\n");
    return g_failures ? 1 : 0;
}
