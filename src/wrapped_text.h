#pragma once
// Word wrap for a multi-line Dear ImGui field, which ImGui 1.91 does not have: the field shows the
// text with some spaces turned into line breaks. That keeps every character where it was, so the
// cursor and the selection stay put while one types, and the text itself keeps its spaces.

#include <imgui.h>

#include <cstddef>
#include <string>
#include <vector>

namespace scc
{

/// One wrapped field's state, kept from frame to frame.
struct WrappedText
{
    std::vector<char> buf;  ///< the text as the field shows it
    std::string shown;      ///< buf as the field had it last
    std::vector<char> soft; ///< per character of shown: a space shown as a line break
    float width = 0.0f;     ///< the width the text wraps at
    bool editing = false;   ///< the field had the keyboard last frame
};

/// Marks in soft the spaces of text[0..len) to show as line breaks for lines at most width wide
/// (in the current font). A word wider than that stays on a line of its own.
void WrapSpaces(const char* text, size_t len, float width, std::vector<char>& soft);

/// A multi-line text field that wraps at spaces: InputTextMultiline over text (cap bytes, cap > 0).
/// True when the text changed this frame.
bool WrappedTextField(const char* id, char* text, size_t cap, const ImVec2& size, WrappedText& w);

} // namespace scc
