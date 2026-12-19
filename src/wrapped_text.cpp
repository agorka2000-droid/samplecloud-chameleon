#include "wrapped_text.h"

#include <algorithm>
#include <cstring>

namespace scc
{

void WrapSpaces(const char* text, size_t len, float width, std::vector<char>& soft)
{
    soft.assign(len, 0);
    const float spaceW = ImGui::CalcTextSize(" ").x;
    float lineW = 0.0f;
    bool lineEmpty = true;
    size_t i = 0;
    auto wordEnd = [&](size_t k) {
        while (k < len && text[k] != ' ' && text[k] != '\n') ++k;
        return k;
    };
    while (i < len)
    {
        if (text[i] == '\n')
        {
            lineW = 0.0f, lineEmpty = true, ++i;
            continue;
        }
        if (text[i] == ' ')
        {
            size_t j = i;
            while (j < len && text[j] == ' ') ++j;
            const size_t k = wordEnd(j);
            const float wordW = ImGui::CalcTextSize(text + j, text + k).x, spacesW = spaceW * float(j - i);
            if (!lineEmpty && k > j && lineW + spacesW + wordW > width)
            {
                soft[j - 1] = 1; // the last space before the word ends the line
                lineW = wordW;
            }
            else
                lineW += spacesW + wordW;
            lineEmpty = false;
            i = k;
            continue;
        }
        const size_t k = wordEnd(i);
        lineW += ImGui::CalcTextSize(text + i, text + k).x;
        lineEmpty = false;
        i = k;
    }
}

namespace
{
// Each frame while the field has the keyboard: carries the line breaks across the edit, then wraps
// the text again. The field's text keeps its length, so the cursor does not move.
int WrapCallback(ImGuiInputTextCallbackData* d)
{
    auto& w = *static_cast<WrappedText*>(d->UserData);
    const size_t len = size_t(d->BufTextLen);
    const std::string now(d->Buf, len);
    if (now != w.shown)
    {
        // the edit since the last frame: line breaks before and after it stay with their text
        size_t pre = 0, suf = 0;
        while (pre < len && pre < w.shown.size() && now[pre] == w.shown[pre]) ++pre;
        while (suf < len - pre && suf < w.shown.size() - pre && now[len - 1 - suf] == w.shown[w.shown.size() - 1 - suf]) ++suf;
        std::vector<char> soft(len, 0);
        for (size_t i = 0; i < pre && i < w.soft.size(); ++i) soft[i] = w.soft[i];
        for (size_t s = 0; s < suf && s < w.soft.size(); ++s) soft[len - 1 - s] = w.soft[w.soft.size() - 1 - s];
        w.soft = std::move(soft);
    }
    std::string text = now;
    for (size_t i = 0; i < len && i < w.soft.size(); ++i)
        if (w.soft[i]) text[i] = ' ';
    WrapSpaces(text.data(), len, w.width, w.soft);
    bool changed = false;
    for (size_t i = 0; i < len; ++i)
    {
        const char want = w.soft[i] ? '\n' : text[i];
        if (d->Buf[i] != want) d->Buf[i] = want, changed = true;
    }
    if (changed) d->BufDirty = true;
    w.shown.assign(d->Buf, len);
    return 0;
}

} // namespace

bool WrappedTextField(const char* id, char* text, size_t cap, const ImVec2& size, WrappedText& w)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    const float fieldW = size.x > 0.0f ? size.x : ImGui::GetContentRegionAvail().x;
    w.width = std::max(20.0f, fieldW - st.FramePadding.x * 2 - st.ScrollbarSize - 2.0f);
    if (w.buf.size() != cap) w.buf.assign(cap, 0);
    if (!w.editing)
    {
        // the text as it is now (an assistant may have filled it in), wrapped to the field
        const size_t len = std::min(std::strlen(text), cap - 1);
        WrapSpaces(text, len, w.width, w.soft);
        for (size_t i = 0; i < len; ++i) w.buf[i] = w.soft[i] ? '\n' : text[i];
        w.buf[len] = 0;
        w.shown.assign(w.buf.data(), len);
    }
    const bool changed = ImGui::InputTextMultiline(id, w.buf.data(), cap, size, ImGuiInputTextFlags_CallbackAlways, WrapCallback, &w);
    w.editing = ImGui::IsItemActive();
    // the field's text with its line breaks back as spaces
    const size_t len = std::strlen(w.buf.data());
    const bool known = w.shown.size() == len && w.soft.size() == len;
    for (size_t i = 0; i < len; ++i) text[i] = known && w.soft[i] ? ' ' : w.buf[i];
    text[len] = 0;
    return changed;
}

} // namespace scc
