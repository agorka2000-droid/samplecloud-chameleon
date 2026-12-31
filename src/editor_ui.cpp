#include "editor_ui.h"

#include "build_date.h"
#include "chameleon_plugin.h"
#include "editor_platform.h"
#include "editor_window.h"
#include "embedded_files.h"
#include "mcp/mcp_hub.h"
#include "mcp/mcp_server.h"
#include "patch_info.h"
#include "plugin_info.h"
#include "plugin_registry.h"
#include "synth_installer.h"
#include "settings.h"
#include "theme.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>

namespace fs = std::filesystem;

namespace scc
{

namespace
{
ImVec4 ColV(uint32_t rgb, float a = 1.0f) { return ImVec4(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a); }
ImU32 Col(uint32_t rgb, float a = 1.0f) { return ImGui::GetColorU32(ColV(rgb, a)); }

bool AccentButton(const char* label, const ImVec2& size = ImVec2(0, 0))
{
    ImGui::PushStyleColor(ImGuiCol_Button, ColV(Th().accentFill));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ColV(Th().accentFillHover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ColV(Th().accentFillActive));
    const bool r = ImGui::Button(label, size);
    ImGui::PopStyleColor(3);
    return r;
}

/// A button drawn as selected (a toggle that is on).
bool ToggleButton(const char* label, bool on, const ImVec2& size = ImVec2(0, 0))
{
    if (on) return AccentButton(label, size);
    return ImGui::Button(label, size);
}

/// A gear (the settings) in a circle of radius r.
void DrawGear(ImDrawList* dl, ImVec2 c, float r, ImU32 col)
{
    const int teeth = 8;
    const float body = r * 0.74f, hole = r * 0.30f;
    for (int i = 0; i < teeth; ++i)
    {
        const float a = float(i) * 6.2831853f / float(teeth);
        const ImVec2 d(std::cos(a), std::sin(a)), n(-d.y, d.x);
        const float base = r * 0.21f, tip = r * 0.15f; // half-widths
        auto at = [&](float along, float across) { return ImVec2(c.x + d.x * along + n.x * across, c.y + d.y * along + n.y * across); };
        dl->AddQuadFilled(at(body - r * 0.1f, -base), at(r, -tip), at(r, tip), at(body - r * 0.1f, base), col);
    }
    dl->AddCircle(c, (body + hole) * 0.5f, col, 0, body - hole);
}

/// A play triangle or a stop square in the middle of the last item.
void DrawPlayIcon(bool stop, ImU32 col)
{
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    const float r = (b.y - a.y) * 0.22f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (stop) dl->AddRectFilled(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, r * 0.2f);
    else dl->AddTriangleFilled(ImVec2(c.x - r * 0.8f, c.y - r * 1.15f), ImVec2(c.x - r * 0.8f, c.y + r * 1.15f), ImVec2(c.x + r * 1.15f, c.y), col);
}

// The top of the upload progress and done cards: the same for both, a little above the middle for
// a block of the done card's height, so that the card does not move as the upload goes on.
float UploadCardTop(float top, float availH, float scale)
{
    return top + std::max(0.0f, (availH - 330.0f * scale) * 0.42f);
}

std::string Ellipsize(const std::string& s, float maxW)
{
    if (ImGui::CalcTextSize(s.c_str()).x <= maxW) return s;
    std::string t = s;
    while (!t.empty())
    {
        t.pop_back();
        while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80) t.pop_back();
        if (ImGui::CalcTextSize((t + "...").c_str()).x <= maxW) break;
    }
    return t.empty() ? std::string() : t + "...";
}

std::string FormatSize(int64_t bytes)
{
    char buf[32];
    if (bytes >= (int64_t(1) << 20))
        std::snprintf(buf, sizeof buf, "%.1f MB", double(bytes) / double(1 << 20));
    else
        std::snprintf(buf, sizeof buf, "%.0f KB", std::max(1.0, double(bytes) / 1024.0));
    return buf;
}

std::string Lower(std::string s)
{
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string Upper(std::string s)
{
    for (auto& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

bool IsPresetFile(const std::string& p)
{
    const std::string ext = Lower(fs::u8path(p).extension().u8string());
    return ext == ".fxp" || ext == ".fxb" || ext == ".vstpreset" || ext == ".odin" || ext == ".mlprog" || ext == ".sxsnp" || ext == ".ff2preset" ||
           ext == ".xml" || ext == ".json" || ext == ".clap-preset";
}

/// The preset fields of an asset (GET /v1/assets item, "preset").
struct PresetMeta
{
    std::string productSlug, productName, category, author;
};

PresetMeta MetaOf(const samplecloud::Asset& a)
{
    PresetMeta m;
    m.author = PresetAuthor(a);
    const auto p = a.raw.find("preset");
    if (p == a.raw.end() || !p->is_object()) return m;
    auto str = [](const nlohmann::json& j, const char* k) {
        const auto it = j.find(k);
        return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    if (const auto pl = p->find("plugin"); pl != p->end() && pl->is_object())
    {
        m.productSlug = str(*pl, "slug");
        m.productName = str(*pl, "name");
    }
    m.category = str(*p, "category");
    return m;
}

/// The width of a chip (Chip) with this text.
float ChipWidth(const std::string& text, bool cross)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    const float line = ImGui::GetTextLineHeight();
    return ImGui::CalcTextSize(text.c_str()).x + st.FramePadding.x * 2 + (cross ? line * 0.6f + st.ItemInnerSpacing.x : 0.0f);
}

/// Before a chip of width w in a run of chips: on the line of the last item if it fits there.
void ChipFlow(bool first, float w)
{
    if (first) return;
    const float gap = ImGui::GetStyle().ItemSpacing.x * 0.5f;
    const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    if (ImGui::GetItemRectMax().x + gap + w <= right) ImGui::SameLine(0, gap);
}

/// A line through text drawn at pos: a tag whose presets are left out.
void StrikeOut(const ImVec2& pos, const std::string& text)
{
    const float line = ImGui::GetTextLineHeight(), y = std::floor(pos.y + line * 0.56f) + 0.5f;
    ImGui::GetWindowDrawList()->AddLine(ImVec2(pos.x - 1.0f, y), ImVec2(pos.x + ImGui::CalcTextSize(text.c_str()).x + 1.0f, y), Col(Th().text),
                                        std::max(1.0f, line / 12.0f));
}

/// A pill with text: a filter in use (on: in the accent, with a cross that says a click removes
/// it) or a tag that one can filter by (outlined: the user's own). True when clicked.
bool Chip(const char* id, const std::string& text, bool cross, bool on, bool struck = false, bool outlined = false)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    const float line = ImGui::GetTextLineHeight();
    const float h = line + st.FramePadding.y;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(ChipWidth(text, cross), h));
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (struck) on = false;
    const uint32_t fill = on ? (hovered ? Th().accentFillHover : Th().accentFill) : (hovered ? Th().headerHover : Th().header);
    dl->AddRectFilled(a, b, Col(fill), h * 0.5f);
    if (outlined && !on) dl->AddRect(a, b, Col(Th().accent), h * 0.5f, 0, std::max(1.0f, line / 14.0f));
    dl->AddText(ImVec2(a.x + st.FramePadding.x, a.y + (h - line) * 0.5f), Col(struck ? Th().textDim : on ? Th().accentText : Th().text), text.c_str());
    if (struck) StrikeOut(ImVec2(a.x + st.FramePadding.x, a.y + (h - line) * 0.5f), text);
    if (cross)
    {
        const float r = line * 0.2f;
        const ImVec2 c(b.x - st.FramePadding.x - line * 0.3f, (a.y + b.y) * 0.5f);
        const ImU32 col = Col(hovered ? Th().text : on ? Th().accentText : Th().textDim);
        const float thick = std::max(1.0f, line / 11.0f);
        dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, thick);
        dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), col, thick);
    }
    return clicked;
}

bool HasTag(const std::vector<std::string>& tags, const std::string& t)
{
    return std::any_of(tags.begin(), tags.end(), [&](const std::string& x) { return Lower(x) == Lower(t); });
}

/// A preset's public tags, then the user's own.
std::vector<std::string> AllTags(const CloudSession::View& v, const samplecloud::Asset& a)
{
    std::vector<std::string> out = a.tags;
    if (const auto own = v.ownTags.find(a.id); own != v.ownTags.end())
        for (const auto& t : own->second)
            if (!HasTag(out, t)) out.push_back(t);
    return out;
}

/// Puts t into tags, or takes it out if it is there.
void ToggleTag(std::vector<std::string>& tags, const std::string& t)
{
    const auto it = std::find_if(tags.begin(), tags.end(), [&](const std::string& x) { return Lower(x) == Lower(t); });
    if (it != tags.end())
        tags.erase(it);
    else
        tags.push_back(t);
}

/// The click just handled asks to leave a tag out: with Alt (Option on a Mac).
bool AltDown() { return ImGui::GetIO().KeyAlt; }

#ifdef __APPLE__
constexpr const char* kExcludeHint = "Option-click or right-click";
#else
constexpr const char* kExcludeHint = "Alt+click or right-click";
#endif

const char* FormatLabel(host::Format f) { return f == host::Format::Clap ? "CLAP" : "VST3"; }

/// a + (b - a) * t, opaque
ImU32 MixCol(uint32_t a, uint32_t b, float t)
{
    const ImVec4 x = ColV(a), y = ColV(b);
    return ImGui::GetColorU32(ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t, x.z + (y.z - x.z) * t, 1.0f));
}

/// a + (b - a) * t as 0xRRGGBB
uint32_t MixRgb(uint32_t a, uint32_t b, float t)
{
    uint32_t r = 0;
    for (int sh = 0; sh <= 16; sh += 8)
    {
        const float x = float((a >> sh) & 255), y = float((b >> sh) & 255);
        r |= uint32_t(std::clamp(std::lround(x + (y - x) * t), 0L, 255L)) << sh;
    }
    return r;
}

/// A text field with a cross at its right end that empties it (shown while it has text). Width as
/// for SetNextItemWidth. True when the text changed, typed or cleared.
bool SearchField(const char* id, const char* hint, char* buf, size_t size, float width)
{
    ImGui::SetNextItemWidth(width);
    ImGui::SetNextItemAllowOverlap();
    bool changed = ImGui::InputTextWithHint(id, hint, buf, size);
    if (!buf[0]) return changed;
    const ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
    const float h = r1.y - r0.y;
    // the cross is the last item on the input's line, so SameLine and the next line work as before
    ImGui::SameLine(0, 0);
    ImGui::SetCursorScreenPos(ImVec2(r1.x - h, r0.y));
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##clear", ImVec2(h, h));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(r1.x - h * 0.5f, r0.y + h * 0.5f);
    if (hovered) dl->AddCircleFilled(c, h * 0.34f, Col(Th().border));
    const float a = h * 0.14f, t = std::max(1.0f, h * 0.06f);
    const ImU32 col = Col(hovered ? Th().text : Th().textDim);
    dl->AddLine(ImVec2(c.x - a, c.y - a), ImVec2(c.x + a, c.y + a), col, t);
    dl->AddLine(ImVec2(c.x - a, c.y + a), ImVec2(c.x + a, c.y - a), col, t);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("Clear");
    if (clicked)
    {
        buf[0] = 0;
        changed = true;
    }
    return changed;
}

// the title's level meter: -48..0 dBFS over the word; green, yellow from -9 dB, red from -3 dB
constexpr float kMeterFloorDb = -48.0f;
constexpr float kMeterWarnDb = -9.0f, kMeterHotDb = -3.0f;
constexpr float kMeterWakeSec = 0.08f, kMeterSleepSec = 0.5f; // silence <-> sound look
constexpr float kMeterReleasePerSec = 24.0f / 60.0f; // 24 dB a second
constexpr float kMeterHoldSec = 1.2f;
constexpr float kClipHoldSec = 1.5f, kClipFadeSec = 0.6f;
float MeterPos(float db) { return std::clamp((db - kMeterFloorDb) / -kMeterFloorDb, 0.0f, 1.0f); }
float MeterDb(float pos) { return kMeterFloorDb + pos * -kMeterFloorDb; }

enum MarkIcon
{
    kLike,
    kDislike,
    kHeart,
};

/// A thumb up or down or a heart in an s x s box at o (drawn on a 16 x 16 grid).
void DrawMarkIcon(ImDrawList* dl, ImVec2 o, float s, int icon, ImU32 col)
{
    const float k = s / 16.0f;
    const bool flip = icon == kDislike;
    auto at = [&](float x, float y) { return ImVec2(o.x + x * k, o.y + (flip ? 16.0f - y : y) * k); };
    if (icon == kHeart)
    {
        dl->AddCircleFilled(at(4.9f, 5.9f), 3.9f * k, col, 24);
        dl->AddCircleFilled(at(11.1f, 5.9f), 3.9f * k, col, 24);
        dl->AddTriangleFilled(at(1.2f, 7.1f), at(14.8f, 7.1f), at(8.0f, 14.6f), col);
        return;
    }
    auto poly = [&](std::initializer_list<ImVec2> pts) {
        ImVec2 v[12];
        int n = 0;
        for (const auto& p : pts) v[n++] = at(p.x, p.y);
        if (flip) std::reverse(v, v + n); // keep the winding the anti-aliasing expects
        dl->AddConvexPolyFilled(v, n, col);
    };
    // the cuff, the hand and the thumb
    const ImVec2 c0 = at(1.0f, 7.0f), c1 = at(4.0f, 15.0f);
    dl->AddRectFilled(ImVec2(c0.x, std::min(c0.y, c1.y)), ImVec2(c1.x, std::max(c0.y, c1.y)), col, 0.8f * k);
    poly({{5.0f, 7.2f}, {7.2f, 6.2f}, {13.6f, 6.2f}, {15.0f, 7.6f}, {13.6f, 14.0f}, {12.4f, 15.0f}, {5.0f, 15.0f}});
    poly({{5.0f, 7.6f}, {8.0f, 1.6f}, {9.2f, 1.4f}, {10.2f, 2.4f}, {9.6f, 6.6f}, {6.8f, 7.4f}});
}
} // namespace

EditorUi::~EditorUi() { m_plugin.StopListening(); }

EditorUi::EditorUi(ChameleonPlugin& plugin, void* nativeWindow) : m_plugin(plugin), m_nativeWindow(nativeWindow)
{
    UseTheme(GetSettings().theme);
    m_synthsFolded = GetSettings().synthsFolded;
    if (std::getenv("SCC_EDITOR_SYNTHS_FOLDED")) m_synthsFolded = true;
    RestoreFilters();
    // Development aids for screenshots from the test host: a page, a theme (not saved).
    if (const char* page = std::getenv("SCC_EDITOR_PAGE"); page && std::strncmp(page, "settings", 8) == 0)
    {
        m_page = Page::Settings; // "settings" or "settings:<section>"
        const std::string section = page[8] == ':' ? page + 9 : "";
        if (section == "folders") m_settingsSection = SettingsSection::Folders;
        if (section == "presets") m_settingsSection = SettingsSection::Presets;
        if (section == "ai") m_settingsSection = SettingsSection::Ai;
        if (section == "account") m_settingsSection = SettingsSection::Account;
    }
    if (const char* page = std::getenv("SCC_EDITOR_PAGE"); page && std::strcmp(page, "upload") == 0 && m_plugin.Hosted()) OpenUpload();
    if (const char* page = std::getenv("SCC_EDITOR_PAGE"); page && std::strcmp(page, "get") == 0) m_page = Page::GetSynths;
    if (const char* page = std::getenv("SCC_EDITOR_PAGE"); page && std::strcmp(page, "patterns") == 0) m_page = Page::Patterns;
    if (std::getenv("SCC_EDITOR_DRAG")) m_devDrag = true;
    if (const char* pattern = std::getenv("SCC_EDITOR_PATTERN")) m_devPattern = std::atoi(pattern);
    if (const char* theme = std::getenv("SCC_EDITOR_THEME")) UseTheme(theme);
    if (const char* synth = std::getenv("SCC_EDITOR_SYNTH")) m_productWanted = synth; // set once the synth is matched
    if (const char* meter = std::getenv("SCC_EDITOR_METER")) m_devMeter = float(std::atof(meter));
    if (const char* sel = std::getenv("SCC_EDITOR_SELECT")) m_devSelect = std::atoi(sel);
    if (const char* hover = std::getenv("SCC_EDITOR_HOVER")) m_devHover = std::atoi(hover); // the n-th result, as if under the mouse
    if (const char* row = std::getenv("SCC_EDITOR_ROW_MENU")) m_devRowMenu = std::atoi(row); // the n-th result's menu, open
    if (const char* del = std::getenv("SCC_EDITOR_DELETE")) m_devDelete = std::atoi(del);
    if (std::getenv("SCC_EDITOR_UPLOAD_DONE")) m_devUploadDone = true; // screenshots of the done page without an upload
    if (const char* stage = std::getenv("SCC_EDITOR_UPLOAD_STAGE")) m_devUploadStage = stage, m_devUploadDone = true;
    if (const char* q = std::getenv("SCC_EDITOR_QUERY")) snprintf(m_query, sizeof m_query, "%s", q), m_queryDirty = true;
    if (const char* load = std::getenv("SCC_EDITOR_LOAD")) m_devLoad = Lower(load);       // a synth's name, loaded once found
    // filters in use (screenshots): an author, a category, tags (comma-separated)
    if (const char* author = std::getenv("SCC_EDITOR_AUTHOR")) m_author = author;
    if (const char* category = std::getenv("SCC_EDITOR_CATEGORY")) m_category = category;
    if (const char* tags = std::getenv("SCC_EDITOR_TAGS"))
        for (std::string t, all = tags; !all.empty();)
        {
            const size_t comma = all.find(',');
            t = all.substr(0, comma);
            all = comma == std::string::npos ? std::string() : all.substr(comma + 1);
            if (!t.empty()) m_tags.push_back(t);
        }
    m_devOpenMenu = std::getenv("SCC_EDITOR_MENU") != nullptr;                             // the synth menu, open
}

void EditorUi::SetupFontsAndStyle(float scale, float rasterizerDensity)
{
    m_scale = scale;
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    const std::vector<fs::path> files = platform::UIFontFiles();
    ImFontConfig cfg;
    cfg.RasterizerDensity = rasterizerDensity;
    cfg.FontDataOwnedByAtlas = false;
    auto addFont = [&](EmbeddedFile file, float px) -> ImFont* {
        ImFont* f = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(file.data), int(file.size), px * scale, &cfg,
                                                   io.Fonts->GetGlyphRangesCyrillic());
        if (!f)
        {
            ImFontConfig def = cfg;
            def.SizePixels = px * scale;
            return io.Fonts->AddFontDefault(&def);
        }
        std::error_code ec;
        if (!files.empty() && fs::exists(files[0], ec))
        {
            ImFontConfig merge;
            merge.RasterizerDensity = rasterizerDensity;
            merge.MergeMode = true; // only the glyphs the built-in font does not have
            io.Fonts->AddFontFromFileTTF(files[0].u8string().c_str(), px * scale, &merge, io.Fonts->GetGlyphRangesCyrillic());
        }
        return f;
    };
    m_fontRegular = addFont(embedded::FontRegular(), 16.0f);
    m_fontSmall = addFont(embedded::FontRegular(), 13.5f);
    m_fontTitle = addFont(embedded::FontMedium(), 19.0f);
    m_fontLabel = addFont(embedded::FontSemiBold(), 11.5f);
    io.FontDefault = m_fontRegular;
    io.Fonts->Build();

    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    st.WindowPadding = ImVec2(14, 10);
    st.FramePadding = ImVec2(10, 5);
    st.ItemSpacing = ImVec2(8, 7);
    st.ItemInnerSpacing = ImVec2(7, 5);
    st.CellPadding = ImVec2(8, 4);
    st.WindowRounding = 0;
    st.ChildRounding = 4;
    st.FrameRounding = 3;
    st.PopupRounding = 4;
    st.GrabRounding = 3;
    st.ScrollbarRounding = 3;
    st.WindowBorderSize = 0;
    st.PopupBorderSize = 1;
    st.ScaleAllSizes(scale);
    ApplyThemeColors();
}

void EditorUi::ApplyThemeColors()
{
    m_appliedTheme = &Th();
    ImVec4* c = ImGui::GetStyle().Colors;
    c[ImGuiCol_Text] = ColV(Th().text);
    c[ImGuiCol_TextDisabled] = ColV(Th().textDim);
    c[ImGuiCol_WindowBg] = ColV(Th().bg);
    c[ImGuiCol_ChildBg] = ColV(Th().panel);
    c[ImGuiCol_PopupBg] = ColV(Th().panel);
    c[ImGuiCol_Border] = ColV(Th().border);
    c[ImGuiCol_FrameBg] = ColV(Th().panel2);
    c[ImGuiCol_FrameBgHovered] = ColV(Th().frameHover);
    c[ImGuiCol_FrameBgActive] = ColV(Th().frameActive);
    c[ImGuiCol_Button] = ColV(Th().panel2);
    c[ImGuiCol_ButtonHovered] = ColV(Th().hover);
    c[ImGuiCol_ButtonActive] = ColV(Th().pressed);
    c[ImGuiCol_Header] = ColV(Th().header);
    c[ImGuiCol_HeaderHovered] = ColV(Th().headerHover);
    c[ImGuiCol_HeaderActive] = ColV(Th().headerActive);
    c[ImGuiCol_CheckMark] = ColV(Th().accent);
    c[ImGuiCol_Separator] = ColV(Th().border);
    c[ImGuiCol_TextSelectedBg] = ColV(Th().accent, 0.35f);
    c[ImGuiCol_ModalWindowDimBg] = ColV(0x000000, 0.55f);
    c[ImGuiCol_TableHeaderBg] = ColV(Th().panel2);
    c[ImGuiCol_TableRowBg] = ColV(Th().panel, 0.0f);
    c[ImGuiCol_TableRowBgAlt] = ColV(Th().text, 0.025f);
    c[ImGuiCol_TableBorderLight] = ColV(Th().border);
    c[ImGuiCol_TableBorderStrong] = ColV(Th().border);
    c[ImGuiCol_PlotHistogram] = ColV(Th().accent);
    // no track: the frame of a list says how far its handle goes
    c[ImGuiCol_ScrollbarBg] = ColV(Th().panel, 0.0f);
    c[ImGuiCol_ScrollbarGrab] = ColV(Th().textDim, 0.55f);
    c[ImGuiCol_ScrollbarGrabHovered] = ColV(Th().textDim, 0.6f);
    c[ImGuiCol_ScrollbarGrabActive] = ColV(Th().textDim);
    c[ImGuiCol_NavCursor] = ColV(Th().accent);
}

void EditorUi::RunDeferredActions()
{
    auto actions = std::move(m_actions);
    m_actions.clear();
    for (auto& a : actions) a();
}

void EditorUi::OnFileDropped(const std::string& utf8Path)
{
    if (!IsPresetFile(utf8Path)) return;
    Later([this, utf8Path] {
        PresetInfo p;
        p.path = utf8Path;
        p.title = fs::u8path(utf8Path).stem().u8string();
        std::string error;
        m_plugin.ApplyPreset(p, error);
    });
}

// =====================================================================================
// Frame
// =====================================================================================

void EditorUi::Frame()
{
    if (m_appliedTheme != &Th()) ApplyThemeColors();
    CloudSession& cloud = m_plugin.Cloud();
    if (!m_productsRequested)
    {
        m_productsRequested = true;
        cloud.LoadProducts();
    }
    if (m_draftLoadsSeen != m_plugin.UploadDraftLoads())
    {
        m_draftLoadsSeen = m_plugin.UploadDraftLoads();
        RestoreUploadDraft();
    }
    if (auto fill = m_plugin.TakeUploadFormFill()) ApplyUploadFill(*fill);

    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##chameleon", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                     ImGuiWindowFlags_NoScrollWithMouse);

    const float barH = float(EditorWindow::kBarHeight) * m_scale;
    // A copy, so that nothing below holds the session's lock (its calls take it too).
    CloudSession::View v;
    cloud.Read([&](const CloudSession::View& x) { v = x; });
    TrackRetry(m_searchRetry, !v.searchError.empty() && v.searchRetryable, v.searching);
    TrackRetry(m_productsRetry, !v.productsError.empty() && v.productsRetryable, v.productsLoading);
    TrackRetry(m_patternsRetry, !v.patternsError.empty() && v.patternsRetryable, v.patternsLoading);
    TrackRetry(m_installRetry, v.installFailed && v.installRetryable, v.installing);
    TrackRetry(m_uploadConfigRetry, !v.uploadConfigError.empty() && v.uploadConfigRetryable, v.uploadConfigLoading);
    TrackRetry(m_uploadRetry, !v.uploadError.empty() && v.uploadRetryable, v.uploading);
    UpdateInstalled(v);
    if (!m_devLoad.empty() && !m_installed.empty())
    {
        for (const auto& d : PluginRegistry::Instance().Plugins(true))
            if (Lower(d.name).find(m_devLoad) != std::string::npos)
            {
                LoadSynth(d);
                break;
            }
        m_devLoad.clear();
    }
    // Over the synth's editor only the bar is ours; a popup there makes the window tall for a
    // while, and the page under it stays empty.
    const bool overSynth = m_plugin.CurrentView() == ChameleonPlugin::View::Plugin && m_plugin.Hosted() && m_plugin.Hosted()->EditorOpen();
    m_barOnly = overSynth;
    DrawBar(v, barH);
    if (overSynth || m_page != Page::Upload) m_plugin.StopListening();
    if (!overSynth && io.DisplaySize.y > barH + 4.0f)
    {
        if (m_page == Page::Settings)
            DrawSettings(v);
        else if (m_page == Page::Upload)
            DrawUpload(v);
        else if (m_page == Page::GetSynths)
            DrawGetSynths(v);
        else if (m_page == Page::Patterns)
            DrawPatterns(v);
        else
            DrawBrowser(v);
    }
    WatchInstallers();
    DrawTerms(v);
    DrawDeletePreset(v);
    DrawOwnTags(v);
    UpdateSearch(v);
    UpdatePatterns(v);
    AutoGet(v);
    AutoApply();
    m_wantsOverlay = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    ImGui::End();
}

void EditorUi::TrackRetry(RetryWait& w, bool failed, bool busy)
{
    if (failed && !busy && (!w.failed || w.pending))
    {
        // a new failure; after Retry it can come back before a frame showed it gone
        if (!w.pending) ++w.failures;
        w.pending = false;
        w.since = std::chrono::steady_clock::now();
    }
    else if (!failed && !busy)
    {
        w.failures = 0; // gone through, or nothing failed
        w.pending = false;
    }
    w.failed = failed;
}

bool EditorUi::RetryButton(const char* id, RetryWait& w, bool small)
{
    const int waitS = std::min(30, 5 << std::min(std::max(w.failures - 1, 0), 3));
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - w.since).count();
    const int left = waitS - int(elapsed);
    char label[64];
    if (left > 0)
        std::snprintf(label, sizeof label, "Retry in %d s###retry%s", left, id);
    else
        std::snprintf(label, sizeof label, "Retry###retry%s", id);
    ImGui::BeginDisabled(left > 0);
    const bool clicked = (small ? ImGui::SmallButton(label) : ImGui::Button(label)) && left <= 0;
    ImGui::EndDisabled();
    if (clicked)
    {
        ++w.failures; // if this attempt fails too, the next wait is longer
        w.pending = true;
        w.since = std::chrono::steady_clock::now();
    }
    return clicked;
}

bool EditorUi::ErrorNotice(const char* id, const char* title, const std::string& message, RetryWait* retry)
{
    const float s = m_scale;
    const float pad = 12.0f * s, bar = 3.0f * s;
    const float width = std::min(ImGui::GetContentRegionAvail().x, 620.0f * s);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();

    // the content first, on top; the panel behind it once its height is known
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    ImGui::PushID(id);
    ImGui::SetCursorScreenPos(ImVec2(p0.x + bar + pad, p0.y + pad));
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - bar - 2 * pad);
    ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().error));
    ImGui::TextUnformatted(title);
    ImGui::PopStyleColor();
    ImGui::TextWrapped("%s", message.c_str());
    ImGui::PopTextWrapPos();
    bool clicked = false;
    if (retry)
    {
        ImGui::Dummy(ImVec2(0, 2.0f * s));
        clicked = RetryButton(id, *retry, false);
    }
    ImGui::EndGroup();
    ImGui::PopID();
    const ImVec2 p1(p0.x + width, ImGui::GetItemRectMax().y + pad);

    dl->ChannelsSetCurrent(0);
    const float r = 6.0f * s;
    dl->AddRectFilled(p0, p1, Col(Th().error, 0.10f), r);
    dl->AddRect(p0, p1, Col(Th().error, 0.35f), r);
    dl->AddRectFilled(p0, ImVec2(p0.x + bar, p1.y), Col(Th().error), r, ImDrawFlags_RoundCornersLeft);
    dl->ChannelsMerge();

    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y));
    ImGui::Dummy(ImVec2(width, ImGui::GetStyle().ItemSpacing.y));
    return clicked;
}

void EditorUi::UpdateInstalled(const CloudSession::View& v)
{
    const uint64_t gen = PluginRegistry::Instance().Generation();
    if (gen == m_registryGeneration && v.productsVersion == m_productsSeen) return;
    m_registryGeneration = gen;
    m_productsSeen = v.productsVersion;
    m_installed = MatchInstalled(v.products, PluginRegistry::Instance().Plugins(false));
    m_installedSlugs.clear();
    for (const auto& p : m_installed) m_installedSlugs.insert(p.product.slug);
    // One that Chameleon can install but nobody made presets for yet is like any other synth
    // sample.cloud does not know: nothing to browse.
    m_installed.erase(std::remove_if(m_installed.begin(), m_installed.end(), [](const InstalledProduct& p) { return p.product.presetCount == 0; }), m_installed.end());
    if (!m_productFilter.empty() &&
        std::none_of(m_installed.begin(), m_installed.end(), [&](const InstalledProduct& p) { return p.product.slug == m_productFilter; }))
        m_productFilter.clear();
    if (!m_productWanted.empty() &&
        std::any_of(m_installed.begin(), m_installed.end(), [&](const InstalledProduct& p) { return p.product.slug == m_productWanted; }))
    {
        m_productFilter = m_productWanted;
        m_productWanted.clear();
    }
}

namespace
{
constexpr std::pair<PresetSort, const char*> kSortNames[] = {
    {PresetSort::Title, "title"}, {PresetSort::Synth, "synth"}, {PresetSort::Category, "category"}, {PresetSort::Author, "author"}};
}

void EditorUi::RestoreFilters()
{
    const BrowserFilters& f = m_plugin.GetBrowserFilters();
    m_patternFilters = m_plugin.Patterns().filters;
    snprintf(m_patternQuery, sizeof m_patternQuery, "%s", m_patternFilters.query.c_str());
    snprintf(m_query, sizeof m_query, "%s", f.query.c_str());
    m_category = f.category;
    m_author = f.author;
    m_tags = f.tags;
    m_notTags = f.notTags;
    m_productWanted = f.product;
    m_heartedOnly = f.hearted;
    for (const auto& [sort, name] : kSortNames)
        if (f.sort == name) m_sort = sort, m_sortDescending = f.descending;
}

void EditorUi::KeepFilters()
{
    BrowserFilters f;
    f.query = m_query;
    f.category = m_category;
    f.author = m_author;
    f.tags = m_tags;
    f.notTags = m_notTags;
    f.product = m_productFilter.empty() ? m_productWanted : m_productFilter; // not matched yet: kept as it was
    f.hearted = m_heartedOnly;
    for (const auto& [sort, name] : kSortNames)
        if (m_sort == sort) f.sort = name, f.descending = m_sortDescending;
    m_plugin.SetBrowserFilters(std::move(f));
}

void EditorUi::UpdateSearch(const CloudSession::View& v)
{
    KeepFilters();
    if (!v.productsLoaded || v.productsLoading) return; // the fresh list says which filter the server takes
    CloudSession::SearchFilters f;
    f.q = m_query;
    f.category = m_category;
    f.author = m_author;
    f.tags = m_tags;
    f.notTags = m_notTags;
    f.heartedOnly = m_heartedOnly;
    f.sort = m_sort;
    f.descending = m_sortDescending;
    for (const auto& p : m_installed)
    {
        f.installed.push_back(p.product.slug);
        if (m_productFilter.empty() || p.product.slug == m_productFilter) f.plugins.push_back(p.product.slug);
    }
    if (m_searchedOnce && f == m_searched && v.catalogVersion == m_catalogSeen) return;
    // typing: wait until it stops for a moment
    if (m_queryDirty && std::chrono::steady_clock::now() - m_queryChanged < std::chrono::milliseconds(350)) return;
    m_queryDirty = false;
    m_searched = f;
    m_searchedOnce = true;
    m_catalogSeen = v.catalogVersion;
    m_plugin.Cloud().Search(f, false);
}

void EditorUi::AutoApply()
{
    // Development aid: SCC_EDITOR_APPLY=<preset file> applies it to the loaded synth once the
    // editor has been open for a second, as a click on a preset does.
    if (m_autoApplyDone) return;
    const char* file = std::getenv("SCC_EDITOR_APPLY");
    const auto now = std::chrono::steady_clock::now();
    if (!file || !*file) m_autoApplyDone = true;
    else if (m_autoApplyAt == std::chrono::steady_clock::time_point{}) m_autoApplyAt = now + std::chrono::seconds(1);
    else if (now >= m_autoApplyAt)
    {
        m_autoApplyDone = true;
        PresetInfo p;
        p.path = file;
        p.title = fs::u8path(p.path).stem().u8string();
        Later([this, p] {
            std::string error;
            m_plugin.ApplyPreset(p, error);
        });
    }
}

void EditorUi::AutoGet(const CloudSession::View& v)
{
    // Development aid: SCC_EDITOR_GET=<n> gets the n-th result once it is there (tests of the
    // whole download-and-apply path from the test host).
    if (m_autoGetDone || v.searching || v.results.empty() || v.installing) return;
    const char* n = std::getenv("SCC_EDITOR_GET");
    if (!n || !*n) return;
    m_autoGetDone = true;
    const size_t i = std::min(v.results.size() - 1, size_t(std::max(0, std::atoi(n))));
    GetPreset(v.results[i]);
}

void EditorUi::GetPreset(const samplecloud::Asset& a)
{
    const PresetMeta m = MetaOf(a);
    m_plugin.Cloud().GetPreset(a.id, a.title, m.productSlug);
}

void EditorUi::StepPreset(const CloudSession::View& v, int dir)
{
    if (v.results.empty()) return;
    if (m_hostedOnly && HostedWithoutPresets()) return; // the list is of other synths
    const std::string& current = m_plugin.Preset().assetId;
    int index = -1;
    for (size_t i = 0; i < v.results.size(); ++i)
        if (v.results[i].id == current) index = int(i);
    int next = index < 0 ? (dir > 0 ? 0 : int(v.results.size()) - 1) : index + dir;
    next = (next + int(v.results.size())) % int(v.results.size());
    GetPreset(v.results[size_t(next)]);
}

// =====================================================================================
// Top bar
// =====================================================================================

bool EditorUi::TipHovered(int hoveredFlags) const
{
    return !m_barOnly && ImGui::IsItemHovered(hoveredFlags);
}

void EditorUi::DrawTitleMeter()
{
    const char* word = "Chameleon";
    const ImVec2 size = ImGui::CalcTextSize(word);
    ImVec2 p = ImGui::GetCursorScreenPos();
    p.y += ImGui::GetStyle().FramePadding.y;
    const bool clicked = ImGui::InvisibleButton("##meter", ImVec2(size.x, ImGui::GetFrameHeight()));

    // the ballistics: an instant rise, a steady fall, a peak hold that waits and then falls
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.1f);
    ChameleonPlugin::OutputPeaks pk = m_plugin.TakeOutputPeaks();
    if (m_devMeter >= 0.0f) pk = {{m_devMeter, m_devMeter * 0.7f}, m_devMeter > 1.0f};
    for (int c = 0; c < 2; ++c)
    {
        const float pos = pk.peak[c] > 0.0f ? MeterPos(20.0f * std::log10(pk.peak[c])) : 0.0f;
        m_meter[c] = std::max(pos, m_meter[c] - kMeterReleasePerSec * dt);
        m_holdAge[c] += dt;
        if (pos >= m_meterHold[c]) m_meterHold[c] = pos, m_holdAge[c] = 0.0f;
        else if (m_holdAge[c] > kMeterHoldSec) m_meterHold[c] = std::max(m_meter[c], m_meterHold[c] - kMeterReleasePerSec * dt);
    }
    const bool sound = std::max(m_meterHold[0], m_meterHold[1]) > 0.0f;
    m_meterActive = sound ? std::min(1.0f, m_meterActive + dt / kMeterWakeSec) : std::max(0.0f, m_meterActive - dt / kMeterSleepSec);
    m_clipAge = pk.clipped ? 0.0f : m_clipAge + dt;
    if (clicked) m_clipAge = 1e9f, m_meterHold[0] = m_meterHold[1] = 0.0f;
    // red while it clips and a moment after, then back to its colors: a chameleon after all
    const float red = m_clipAge < kClipHoldSec ? 1.0f : std::max(0.0f, 1.0f - (m_clipAge - kClipHoldSec) / kClipFadeSec);

    const Theme& th = Th();
    auto tint = [&](uint32_t rgb) { return Col(MixRgb(rgb, th.error, red)); };
    // silence: the plain light title; sound: dark letters for the level to fill
    const ImU32 base = tint(MixRgb(th.accentText, MixRgb(th.panel, th.accentText, 0.26f), m_meterActive));
    const ImU32 lit = tint(th.ok), warm = tint(th.warn), hot = tint(th.error), hold = tint(th.text);

    // the halves meet in the middle of the capitals, not of the line: "Chameleon" has no descenders
    ImFont* font = ImGui::GetFont();
    float mid = p.y + size.y * 0.55f;
    if (const ImFontGlyph* g = font->FindGlyphNoFallback('C'))
        mid = p.y + (g->Y0 + g->Y1) * 0.5f * (ImGui::GetFontSize() / font->FontSize);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddText(p, base, word);
    const float warnX = p.x + size.x * MeterPos(kMeterWarnDb), hotX = p.x + size.x * MeterPos(kMeterHotDb);
    for (int c = 0; c < 2; ++c)
    {
        const float y0 = c == 0 ? p.y - 2.0f : mid, y1 = c == 0 ? mid : p.y + size.y + 2.0f;
        auto band = [&](float x0, float x1, ImU32 col) {
            if (x1 <= x0) return;
            dl->PushClipRect(ImVec2(x0, y0), ImVec2(x1, y1), true);
            dl->AddText(p, col, word);
            dl->PopClipRect();
        };
        const float x = p.x + size.x * m_meter[c];
        band(p.x, std::min(x, warnX), lit);
        band(warnX, std::min(x, hotX), warm);
        band(hotX, x, hot);
        if (m_meterHold[c] > 0.0f)
        {
            const float hx = p.x + size.x * m_meterHold[c];
            const float w = std::max(1.5f, 2.0f * m_scale);
            band(hx - w, hx, hold);
        }
    }

    if (TipHovered())
    {
        auto db = [](float pos) { return pos > 0.0f ? MeterDb(pos) : -INFINITY; };
        ImGui::SetTooltip("Output peaks: left %.1f dB, right %.1f dB\n%s", db(m_meterHold[0]), db(m_meterHold[1]),
                          red > 0.0f ? "Red: the output went over 0 dBFS. Turn the synth down. Click to reset."
                                     : "The letters fill with the level: the upper half is left, the lower half right.");
    }
}

void EditorUi::DrawBar(const CloudSession::View& v, float height)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetWindowPos();
    const float w = ImGui::GetWindowWidth();
    dl->AddRectFilled(origin, ImVec2(origin.x + w, origin.y + height), Col(Th().panel));
    dl->AddLine(ImVec2(origin.x, origin.y + height - 1), ImVec2(origin.x + w, origin.y + height - 1), Col(Th().border));

    const ImGuiStyle& st = ImGui::GetStyle();
    const float s = m_scale;
    const float frameH = ImGui::GetFrameHeight();
    const float y = (height - frameH) * 0.5f;

    // The right side first: the MCP badge, the views and the settings gear. The left side gets
    // what is left, so a narrow window (a small synth editor) shortens it instead of overlapping.
    const bool pluginView = m_plugin.CurrentView() == ChameleonPlugin::View::Plugin;
    const float bw = 70.0f * s, uw = 70.0f * s, gw = frameH;
    const float badgeW = McpBadgeWidth();
    // over a narrow synth the Patterns button gives its place to the preset's name; Play stays
    const bool patternsButton = !pluginView || w >= 760.0f * s;
    const float pw = 74.0f * s;
    const float rightX = w - st.WindowPadding.x - (gw + 8.0f * s + uw + 8.0f * s + bw * 2 + 4.0f * s + (patternsButton ? pw + 4.0f * s : 0.0f) + 8.0f * s + gw);
    const float leftEnd = rightX - (badgeW > 0 ? badgeW + 10.0f * s : 0.0f) - 12.0f * s;

    // the hosted plugin
    std::string pluginLabel;
    if (auto* h = m_plugin.Hosted())
        pluginLabel = h->Desc().name + "  " + FormatLabel(h->Desc().format);
    else if (!m_plugin.Missing().name.empty())
        pluginLabel = "Missing: " + m_plugin.Missing().name;
    else
        pluginLabel = "Choose a synth";
    pluginLabel += "  v";
    const float arrowsW = frameH * 2 + 2.0f * s + st.ItemSpacing.x * 2;
    const float pluginW = std::min(ImGui::CalcTextSize(pluginLabel.c_str()).x, 220.0f * s) + st.FramePadding.x * 2;

    // name, when the preset title keeps some room
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, y));
    ImGui::PushFont(m_fontTitle);
    const float titleW = ImGui::CalcTextSize("Chameleon").x + 16.0f * s;
    if (leftEnd - st.WindowPadding.x - titleW - pluginW - arrowsW >= 140.0f * s)
    {
        ImGui::AlignTextToFramePadding();
        DrawTitleMeter();
        ImGui::SameLine(0, 16.0f * s);
    }
    ImGui::PopFont();

    ImGui::SetCursorPosY(y);
    const float pluginMax = std::clamp(leftEnd - ImGui::GetCursorPosX() - arrowsW - 60.0f * s, 60.0f * s, 220.0f * s);
    if (!m_plugin.Missing().name.empty() && !m_plugin.Hosted()) ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().warn));
    else ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().text));
    if (ImGui::Button((Ellipsize(pluginLabel, pluginMax) + "##plugin").c_str())) ImGui::OpenPopup("##pluginMenu");
    ImGui::PopStyleColor();
    if (!m_plugin.MissingReason().empty() && TipHovered())
        ImGui::SetTooltip("%s: %s", m_plugin.Missing().name.c_str(), m_plugin.MissingReason().c_str());
    else if (TipHovered())
        ImGui::SetTooltip("Load a synth on its own, without a preset. Then its presets on sample.cloud are listed.");
    if (m_devOpenMenu)
    {
        ImGui::OpenPopup("##pluginMenu");
        m_devOpenMenu = false;
    }
    DrawPluginMenu();
    ImGui::SameLine();

    // the preset: arrows and its title (or the last status)
    ImGui::SetCursorPosY(y);
    bool stepPrev = ImGui::ArrowButton("##prev", ImGuiDir_Left);
    if (TipHovered()) ImGui::SetTooltip("Previous preset in the list");
    ImGui::SameLine(0, 2.0f * s);
    bool stepNext = ImGui::ArrowButton("##next", ImGuiDir_Right);
    if (TipHovered()) ImGui::SetTooltip("Next preset in the list");
    if (stepPrev || stepNext) StepPreset(v, stepNext ? 1 : -1);
    ImGui::SameLine();
    if (const float avail = leftEnd - ImGui::GetCursorPosX(); avail >= 24.0f * s)
    {
        std::string text = m_plugin.Preset().title;
        uint32_t color = Th().text;
        if (v.installing)
        {
            text = v.installMessage;
            color = Th().textDim;
        }
        else if (text.empty() && m_plugin.StatusIsError())
        {
            text = m_plugin.StatusText();
            color = Th().error;
        }
        else if (text.empty())
        {
            text = !m_plugin.Hosted()        ? ""
                   : HostedWithoutPresets() ? "No presets for this synth on sample.cloud yet"
                                            : "No preset from sample.cloud yet";
            color = Th().textDim;
        }
        ImGui::SetCursorPosY(y);
        ImGui::AlignTextToFramePadding();
        const std::string shown = Ellipsize(text, avail);
        ImGui::TextColored(ColV(color), "%s", shown.c_str());
        const bool tip = TipHovered();
        // An error stands after the preset's name, never in its place; the Presets page has it in
        // the status line.
        const bool statusLine = m_page == Page::Browser && m_plugin.CurrentView() == ChameleonPlugin::View::Browse;
        if (!v.installing && m_plugin.StatusIsError() && text != m_plugin.StatusText() && !statusLine)
            if (const float left = avail - ImGui::CalcTextSize(shown.c_str()).x - 12.0f * s; left >= 60.0f * s)
            {
                ImGui::SameLine(0, 12.0f * s);
                ImGui::TextColored(ColV(Th().error), "%s", Ellipsize(m_plugin.StatusText(), left).c_str());
                if (TipHovered()) ImGui::SetTooltip("%s", m_plugin.StatusText().c_str());
            }
        if (tip)
        {
            if (!m_plugin.StatusText().empty()) ImGui::SetTooltip("%s", m_plugin.StatusText().c_str());
            else if (shown != text) ImGui::SetTooltip("%s", text.c_str());
        }
    }

    // right side
    if (badgeW > 0)
    {
        ImGui::SetCursorPos(ImVec2(rightX - badgeW - 10.0f * s, 0));
        DrawMcpBadge(height);
    }
    ImGui::SetCursorPos(ImVec2(rightX, y));
    {
        const bool playing = m_plugin.PatternPlaying();
        const auto& pattern = m_plugin.Patterns().pattern;
        if (ToggleButton("##patternplay", playing, ImVec2(gw, gw)))
        {
            if (pattern) TogglePattern();
            else OpenPatterns();
        }
        DrawPlayIcon(playing, Col(playing ? Th().accentText : pattern ? Th().text : Th().textDim));
        if (TipHovered())
        {
            if (!pattern) ImGui::SetTooltip("Pick a pattern: it loops through the synth while you step through presets");
            else ImGui::SetTooltip("%s the pattern: %s", playing ? "Stop" : "Play", pattern->name.c_str());
        }
    }
    ImGui::SameLine(0, 8.0f * s);
    ImGui::BeginDisabled(!m_plugin.Hosted());
    if (ToggleButton("Upload", !pluginView && m_page == Page::Upload, ImVec2(uw, 0))) OpenUpload();
    ImGui::EndDisabled();
    if (TipHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(m_plugin.Hosted() ? "Upload the synth's current sound to your sample.cloud profile" : "Load a synth first");
    ImGui::SameLine(0, 8.0f * s);
    if (ToggleButton("Presets", !pluginView && m_page == Page::Browser, ImVec2(bw, 0)))
    {
        m_page = Page::Browser;
        Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
    }
    if (patternsButton)
    {
        ImGui::SameLine(0, 4.0f * s);
        if (ToggleButton("Patterns", !pluginView && m_page == Page::Patterns, ImVec2(pw, 0))) OpenPatterns();
        if (TipHovered()) ImGui::SetTooltip("Loops to hear the synth with, and to drag into the DAW");
    }
    ImGui::SameLine(0, 4.0f * s);
    ImGui::BeginDisabled(!m_plugin.Hosted() || !m_plugin.Hosted()->HasEditor());
    if (ToggleButton("Synth", pluginView, ImVec2(bw, 0))) Later([this] { m_plugin.SetView(ChameleonPlugin::View::Plugin); });
    ImGui::EndDisabled();
    if (TipHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("The synth's own editor");
    ImGui::SameLine(0, 8.0f * s);
    const bool settingsOn = !pluginView && m_page == Page::Settings;
    if (ToggleButton("##settings", settingsOn, ImVec2(gw, gw)))
    {
        m_page = Page::Settings;
        Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
    }
    {
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const bool hot = settingsOn || ImGui::IsItemHovered();
        DrawGear(dl, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), gw * 0.29f, Col(hot ? Th().text : Th().textDim));
    }
    if (TipHovered()) ImGui::SetTooltip("Settings");
    ImGui::SetCursorPos(ImVec2(0, height));
}

float EditorUi::McpBadgeWidth() const
{
    // on in the settings, or started by SCC_MCP_PORT (the test host) whatever they say
    const auto status = mcp::Server::Instance().GetStatus();
    if (!GetSettings().mcpEnabled && !status.running && status.error.empty()) return 0.0f;
    const float fontSize = ImGui::GetFontSize() * 0.85f;
    float w = ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, "mcp").x + 2 * fontSize * 0.55f;
    if (status.running && status.invalidToken)
        w += ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, "invalid token").x + fontSize * 0.5f;
    return w;
}

void EditorUi::DrawMcpBadge(float barHeight)
{
    using mcp::Server;
    const Server::Status status = Server::Instance().GetStatus();
    const float fontSize = ImGui::GetFontSize() * 0.85f;
    const ImVec2 textSize = ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, "mcp");
    const ImVec2 padding(fontSize * 0.55f, fontSize * 0.15f);
    const ImVec2 size(textSize.x + 2 * padding.x, textSize.y + 2 * padding.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (status.running && status.invalidToken)
    {
        // a client keeps sending an old token: say so before the badge
        const ImVec2 noticeSize = ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, "invalid token");
        ImGui::SetCursorPosY((barHeight - noticeSize.y) * 0.5f);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy(noticeSize);
        dl->AddText(ImGui::GetFont(), fontSize, at, IM_COL32(235, 80, 80, 255), "invalid token");
        if (TipHovered()) ImGui::SetTooltip("A client sent a wrong token lately. Copy the token again from Settings, AI assistants.");
        ImGui::SameLine(0.0f, fontSize * 0.5f);
    }
    ImGui::SetCursorPosY((barHeight - size.y) * 0.5f);
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const std::string endpoint = "http://127.0.0.1:" + std::to_string(status.port) + "/mcp";
    if (ImGui::InvisibleButton("##mcpBadge", size))
    {
        if (status.running)
            ImGui::SetClipboardText(endpoint.c_str());
        else
        {
            m_page = Page::Settings; // what is wrong, and the port to change
            m_settingsSection = SettingsSection::Ai;
            Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
        }
    }
    const bool rejected = status.running && status.activity == Server::Activity::Rejected;
    const bool accepted = status.running && status.activity == Server::Activity::Accepted;
    const ImU32 background = rejected ? IM_COL32(166, 55, 55, 255) : accepted ? IM_COL32(39, 119, 69, 255) : IM_COL32(76, 76, 76, 255);
    dl->AddRectFilled(position, ImVec2(position.x + size.x, position.y + size.y), background, size.y * 0.5f);
    dl->AddText(ImGui::GetFont(), fontSize, ImVec2(position.x + padding.x, position.y + padding.y), IM_COL32(240, 240, 240, 255), "mcp");
    // on in the settings but not listening (the port is taken): crossed out, apart from idle gray
    if (!status.running)
        dl->AddLine(ImVec2(position.x + size.x * 0.15f, position.y + size.y * 0.8f), ImVec2(position.x + size.x * 0.85f, position.y + size.y * 0.2f),
                    IM_COL32(240, 240, 240, 255), std::max(1.5f, fontSize * 0.1f));
    if (TipHovered())
    {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
        if (!status.running)
        {
            ImGui::TextUnformatted("MCP: server not running");
            ImGui::TextUnformatted(status.error.empty() ? "Starting." : ("Not running: " + status.error + ".").c_str());
            ImGui::TextUnformatted("Click to open the settings and choose another port.");
        }
        else
        {
            if (rejected)
            {
                ImGui::TextUnformatted("MCP: request rejected");
                if (!status.rejectionReason.empty()) ImGui::TextUnformatted(status.rejectionReason.c_str());
            }
            else if (accepted)
            {
                ImGui::TextUnformatted("MCP: recent client activity");
                for (const auto& client : status.clients)
                {
                    ImGui::Separator();
                    ImGui::Text("Reported client: %s", client.name.empty() ? "Unknown client" : client.name.c_str());
                    if (!client.version.empty()) ImGui::Text("Version: %s", client.version.c_str());
                    const std::string address =
                        (client.address.find(':') == std::string::npos ? client.address : "[" + client.address + "]") + ":" + std::to_string(client.port);
                    ImGui::Text("Address: %s", address.c_str());
                    if (!client.userAgent.empty()) ImGui::Text("User-Agent: %s", client.userAgent.c_str());
                }
                ImGui::Separator();
            }
            else
                ImGui::TextUnformatted("MCP: waiting for a client");
            if (status.calls > 0) ImGui::Text("%llu tool calls since it started", static_cast<unsigned long long>(status.calls));
            ImGui::TextUnformatted(endpoint.c_str());
            ImGui::TextUnformatted("Click to copy URL");
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

}

void EditorUi::LoadSynth(const host::PluginDesc& d)
{
    // its presets only, when sample.cloud has some; else the synth alone
    if (const InstalledProduct* p = ProductOf(m_installed, d))
    {
        m_productFilter = p->product.slug;
        m_category.clear();
        m_hostedOnly = false;
    }
    else
    {
        m_productFilter.clear();
        m_hostedOnly = true;
    }
    m_synthLoading = true;
    Later([this, d] {
        std::string error;
        m_plugin.LoadHosted(d, error);
        m_synthLoading = false;
    });
}

const host::PluginDesc* EditorUi::HostedWithoutPresets() const
{
    const auto* h = m_plugin.Hosted();
    if (!h || ProductOf(m_installed, h->Desc())) return nullptr;
    return &h->Desc();
}

void EditorUi::DrawNoPresets(const host::PluginDesc& d)
{
    ImGui::Spacing();
    ImGui::PushTextWrapPos(std::min(ImGui::GetContentRegionAvail().x, 560.0f * m_scale));
    ImGui::PushFont(m_fontTitle);
    ImGui::Text("No presets for %s on sample.cloud yet", d.name.c_str());
    ImGui::PopFont();
    ImGui::Spacing();
    ImGui::TextWrapped("%s is loaded and plays as usual. Its own presets are in its editor: open it with Synth.", d.name.c_str());
    ImGui::Spacing();
    ImGui::TextWrapped("Made a sound worth keeping? Upload puts it on your sample.cloud profile, with a preview Chameleon plays.");
    ImGui::Spacing();
    auto* h = m_plugin.Hosted();
    ImGui::BeginDisabled(!h || !h->HasEditor());
    if (AccentButton(("Open " + d.name).c_str())) Later([this] { m_plugin.SetView(ChameleonPlugin::View::Plugin); });
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Upload this sound")) OpenUpload();
    ImGui::SameLine();
    if (ImGui::Button("Presets of other synths")) m_hostedOnly = false;
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Picking one of them loads its synth in place of %s", d.name.c_str());
    ImGui::PopTextWrapPos();
}

void EditorUi::DrawPluginMenu()
{
    if (!ImGui::IsPopupOpen("##pluginMenu")) m_synthQuery[0] = 0;
    if (!ImGui::BeginPopup("##pluginMenu")) return;
    // the loaded preset's page; first, as the list of synths may be long
    if (const auto& preset = m_plugin.Preset(); m_plugin.Hosted() && !preset.assetId.empty())
    {
        if (ImGui::Selectable("Open this preset on sample.cloud")) Later([url = CloudSession::AssetPageUrl(preset.assetId)] { platform::OpenUrl(url.c_str()); });
        ImGui::Separator();
    }
    const auto plugins = PluginRegistry::Instance().Plugins(true);
    std::string prefer = GetSettings().preferFormat;
    if (prefer != "vst3") prefer = "clap";
    if (plugins.empty())
        ImGui::TextDisabled("No instruments found yet. See Settings > Plugins.");
    else
    {
        // the same switch as in Settings > Presets
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Load a synth without a preset. Installed as both, load the");
        ImGui::SameLine();
        for (const char* f : {"clap", "vst3"})
        {
            if (ImGui::RadioButton(f == std::string("clap") ? "CLAP" : "VST3", prefer == f) && prefer != f)
            {
                Settings s = GetSettings();
                s.preferFormat = f;
                if (SetSettings(s)) prefer = f;
            }
            ImGui::SameLine();
        }
        ImGui::NewLine();
        if (plugins.size() > 8)
        {
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            SearchField("##synth-filter", "Filter", m_synthQuery, sizeof m_synthQuery, -FLT_MIN);
        }
    }

    // One row per synth: its CLAP and VST3 builds together. A sample.cloud product groups its
    // plugins by their ids; other synths go by name ("Odin2" and "Odin 2" are one).
    struct Group
    {
        std::string key;
        const InstalledProduct* product = nullptr;
        std::vector<const host::PluginDesc*> builds;
    };
    std::vector<Group> groups;
    for (const auto& d : plugins)
    {
        const InstalledProduct* p = ProductOf(m_installed, d);
        const std::string key = p ? "product:" + p->product.slug : "name:" + NormalizeName(d.name);
        auto g = std::find_if(groups.begin(), groups.end(), [&](const Group& x) { return x.key == key; });
        if (g == groups.end()) g = groups.insert(groups.end(), Group{key, p, {}});
        g->builds.push_back(&d);
    }
    auto pick = [&](const Group& g) {
        for (const auto* d : g.builds)
            if (host::FormatName(d->format) == prefer) return d;
        return g.builds.front();
    };

    const std::string query = Lower(m_synthQuery);
    const auto* h = m_plugin.Hosted();
    // the ones sample.cloud has presets for first
    for (int pass = 0; pass < 2; ++pass)
    {
        bool header = false;
        for (const Group& g : groups)
        {
            if ((g.product != nullptr) != (pass == 0)) continue;
            const host::PluginDesc& d = *pick(g);
            if (!query.empty() && Lower(d.name).find(query) == std::string::npos && Lower(d.vendor).find(query) == std::string::npos) continue;
            if (!header)
            {
                ImGui::Spacing();
                ImGui::PushFont(m_fontLabel);
                ImGui::TextDisabled(pass == 0 ? "WITH PRESETS ON SAMPLE.CLOUD" : "OTHER INSTRUMENTS");
                ImGui::PopFont();
                header = true;
            }
            const bool current = h && std::any_of(g.builds.begin(), g.builds.end(), [&](const host::PluginDesc* b) {
                                     return h->Desc().format == b->format && h->Desc().id == b->id;
                                 });
            std::string formats = FormatLabel(d.format);
            for (const auto* b : g.builds)
                if (b->format != d.format && formats.find(FormatLabel(b->format)) == std::string::npos) formats += std::string(" + ") + FormatLabel(b->format);
            const std::string label = d.name + "  (" + formats + (d.vendor.empty() ? "" : ", " + d.vendor) + ")##" + g.key;
            if (ImGui::Selectable(label.c_str(), current)) LoadSynth(d);
            if (g.builds.size() > 1)
            {
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Loads the %s, as set above. Right-click to load another build.", FormatLabel(d.format));
                if (ImGui::BeginPopupContextItem())
                {
                    for (const auto* b : g.builds)
                    {
                        const std::string other = std::string("Load the ") + FormatLabel(b->format) + "##" + b->path + b->id;
                        if (ImGui::Selectable(other.c_str(), h && h->Desc().format == b->format && h->Desc().id == b->id))
                        {
                            LoadSynth(*b);
                            ImGui::CloseCurrentPopup();
                        }
                    }
                    ImGui::EndPopup();
                }
            }
        }
    }
    ImGui::Separator();
    if (ImGui::Selectable("Get more synths...")) OpenGetSynths();
    if (m_plugin.Hosted())
    {
        if (ImGui::Selectable("Unload the synth")) Later([this] { m_plugin.UnloadHosted(); });
    }
    ImGui::EndPopup();
}

// =====================================================================================
// Browser
// =====================================================================================

void EditorUi::DrawBrowser(const CloudSession::View& v)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, ImGui::GetCursorPosY() + st.WindowPadding.y));
    const float statusH = ImGui::GetFrameHeightWithSpacing() + st.WindowPadding.y;
    const float bodyH = std::max(60.0f, ImGui::GetContentRegionAvail().y - statusH);

    if (m_installed.empty())
    {
        ImGui::BeginChild("##nothing", ImVec2(0, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding);
        DrawNothingInstalled(v);
        ImGui::EndChild();
    }
    else
    {
        const float sideW = std::min(340.0f * m_scale, ImGui::GetContentRegionAvail().x * 0.38f);
        ImGui::BeginChild("##side", ImVec2(sideW, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding);
        DrawSidebar(v, sideW);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##main", ImVec2(0, bodyH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
        DrawAccount(v);
        DrawResults(v);
        ImGui::EndChild();
    }
    DrawStatus(v);
}

// =====================================================================================
// Patterns
// =====================================================================================

namespace
{
struct Choice
{
    const char *value, *label;
};
constexpr Choice kRoles[] = {{"", "All"}, {"chords", "Chords"}, {"bass", "Bass"}, {"arp", "Arp"}, {"melody", "Melody"}, {"drums", "Drums"}};
constexpr Choice kScales[] = {{"", "Any scale"},     {"major", "Major"},   {"minor", "Minor"},           {"dorian", "Dorian"},
                              {"phrygian", "Phrygian"}, {"lydian", "Lydian"}, {"mixolydian", "Mixolydian"}, {"locrian", "Locrian"}};
constexpr Choice kVoices[] = {{"", "Mono and poly"}, {"mono", "One note at a time"}, {"poly", "Several notes at once"}};
constexpr Choice kTimings[] = {{"", "Any timing"}, {"straight", "Straight"}, {"swing", "Swing"}, {"triplets", "Triplets"}, {"played", "Played by hand"}};
constexpr Choice kPatternControls[] = {{"sustain", "Sustain pedal"}, {"modulation", "Mod wheel"},      {"pitch-bend", "Pitch bend"}, {"brightness", "Brightness"},
                                       {"expression", "Expression"}, {"pressure", "Aftertouch"},       {"breath", "Breath"},         {"soft", "Soft pedal"},
                                       {"sostenuto", "Sostenuto pedal"}};
constexpr int kBarChoices[] = {0, 1, 2, 4, 8, 16};

template <size_t N>
const char* LabelOf(const Choice (&choices)[N], const std::string& value)
{
    for (const auto& c : choices)
        if (value == c.value) return c.label;
    return value.c_str();
}

template <size_t N>
void ChoiceCombo(const char* id, const Choice (&choices)[N], std::string& value, float width)
{
    ImGui::SetNextItemWidth(width);
    if (!ImGui::BeginCombo(id, LabelOf(choices, value))) return;
    for (const auto& c : choices)
        if (ImGui::Selectable(c.label, value == c.value)) value = c.value;
    ImGui::EndCombo();
}

std::string BarsText(int bars) { return std::to_string(bars) + (bars == 1 ? " bar" : " bars"); }

std::string BpmText(double bpm)
{
    char b[32];
    std::snprintf(b, sizeof b, std::abs(bpm - std::round(bpm)) < 0.005 ? "%.0f" : "%.2f", bpm);
    return b;
}

/// The names as the editor's font can draw them: it has no long dashes.
std::string PlainDashes(std::string s)
{
    for (size_t i; (i = s.find("\xE2\x80\x93")) != std::string::npos;) s.replace(i, 3, "-");
    return s;
}

/// How far a tonic moves a pattern that has no key.
std::string ShiftText(int tonic)
{
    const int by = KeyShift(0, tonic);
    return (by > 0 ? "+" : "") + std::to_string(by) + (std::abs(by) == 1 ? " semitone" : " semitones");
}
} // namespace

void EditorUi::OpenPatterns()
{
    m_page = Page::Patterns;
    Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
}

std::string EditorUi::PlayedKey(const Pattern& p) const
{
    const PatternSettings& s = m_plugin.Patterns().settings;
    if (p.tonic < 0) return {};
    return KeyName(s.tonic < 0 ? p.tonic : s.tonic, p.scale);
}

void EditorUi::TogglePattern()
{
    m_patternError.clear();
    if (m_plugin.PatternPlaying())
    {
        m_plugin.StopPattern();
        return;
    }
    m_patternSince = std::chrono::steady_clock::now();
    if (!m_plugin.PlayPattern()) m_patternError = !m_plugin.Hosted() ? "Load a synth first: a pattern plays through it." : "The DAW is not running its audio.";
}

void EditorUi::PickPattern(const std::shared_ptr<const Pattern>& p)
{
    m_patternError.clear();
    const auto& now = m_plugin.Patterns().pattern;
    const bool same = now && now->id == p->id;
    if (same && m_plugin.PatternPlaying())
    {
        m_plugin.StopPattern();
        return;
    }
    if (!same) m_plugin.SetPattern(p); // one that plays gives way to it
    if (!m_plugin.PatternPlaying()) TogglePattern();
}

void EditorUi::DragPattern(const std::shared_ptr<const Pattern>& p)
{
    if (m_draggingOut) return;
    m_draggingOut = true;
    ImGui::ClearActiveID(); // the system's drag takes over: the release is no click on the row
    Later([this, p] {
        const PatternState& state = m_plugin.Patterns();
        const bool picked = state.pattern && state.pattern->id == p->id;
        const double own = state.settings.bpm > 0.0 ? state.settings.bpm : p->bpm;
        const double bpm = picked ? m_plugin.PatternTempo() : state.settings.followDaw && m_plugin.DawTempo() > 0.0 ? m_plugin.DawTempo() : own;
        std::string error;
        const std::string path = WritePatternFileIn(CloudSession::DataFolder() + "/patterns", *p, state.settings.For(*p), bpm, PlayedKey(*p), error);
        std::weak_ptr<int> alive = m_alive;
        const auto ended = [this, alive] {
            if (!alive.expired()) m_draggingOut = false;
        };
        if (!path.empty() && platform::DragFileOut(m_nativeWindow, path, ended)) return;
        m_draggingOut = false;
        m_patternError = error.empty() ? "Could not drag the pattern out" : error; // until the next click
    });
}

void EditorUi::UpdatePatterns(const CloudSession::View& v)
{
    m_plugin.SetPatternFilters(m_patternFilters);
    const bool mine = m_patternFilters.mine;
    if (mine && v.account != CloudSession::Account::SignedIn)
    {
        m_patternsSearchedOnce = false; // signed in again, perhaps as somebody else
        return;
    }
    if (m_page != Page::Patterns) return;
    if (m_patternsSearchedOnce && (m_patternFilters == m_patternsSearched || (mine && m_patternsSearched.mine && v.ownPatternsLegacy))) return;
    // typing: wait until it stops for a moment
    if (m_patternQueryDirty && std::chrono::steady_clock::now() - m_patternQueryChanged < std::chrono::milliseconds(350)) return;
    m_patternQueryDirty = false;
    m_patternsSearched = m_patternFilters;
    m_patternsSearchedOnce = true;
    m_plugin.Cloud().LoadPatternGenres(); // once
    m_plugin.Cloud().LoadPatterns(m_patternFilters, false);
    m_patternsToTop = true;
}

const std::vector<std::shared_ptr<const Pattern>>& EditorUi::OwnPatterns(const CloudSession::View& v)
{
    if (m_ownPatternsFrom != v.uploadConfig.sequences)
    {
        m_ownPatternsFrom = v.uploadConfig.sequences;
        m_ownPatterns.clear();
        for (const auto& s : *v.uploadConfig.sequences)
            if (s.category.empty() && s.id.rfind("pat_", 0) == 0)
                if (auto p = PatternFromNotes(s.id, s.name, s.notes, s.tempo)) m_ownPatterns.push_back(std::make_shared<const Pattern>(std::move(*p)));
    }
    return m_ownPatterns;
}

void EditorUi::DrawPatterns(const CloudSession::View& v)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, ImGui::GetCursorPosY() + st.WindowPadding.y));
    const float bodyH = std::max(60.0f, ImGui::GetContentRegionAvail().y - st.WindowPadding.y);
    const float sideW = std::min(270.0f * m_scale, ImGui::GetContentRegionAvail().x * 0.36f);
    ImGui::BeginChild("##patside", ImVec2(sideW, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding);
    DrawPatternFilters(v);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##patmain", ImVec2(0, bodyH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    const float stripH = PatternStripHeight();
    DrawPatternList(v, std::max(ImGui::GetFrameHeight() * 3.0f, ImGui::GetContentRegionAvail().y - stripH - st.ItemSpacing.y));
    DrawPatternStrip(stripH);
    ImGui::EndChild();
}

void EditorUi::DrawPatternFilters(const CloudSession::View& v)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    PatternFilters& f = m_patternFilters;
    const float half = std::floor((ImGui::GetContentRegionAvail().x - st.ItemSpacing.x) * 0.5f);
    if (ToggleButton("Library", !f.mine, ImVec2(half, 0))) f.mine = false;
    ImGui::SameLine();
    if (ToggleButton("My patterns", f.mine, ImVec2(half, 0)))
    {
        f.mine = true;
        m_patternsSearchedOnce = false; // one may have been added on the site since
        if (v.ownPatternsLegacy && v.account == CloudSession::Account::SignedIn && !v.uploadConfigLoading) m_plugin.Cloud().LoadUploadConfig();
    }
    if (f.mine && v.ownPatternsLegacy)
    {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().textDim));
        ImGui::TextWrapped("The patterns you made on sample.cloud. Here they have their notes and tempo, not yet their key and the movements of pedals and wheels.");
        ImGui::PopStyleColor();
        ImGui::Spacing();
        if (ImGui::Button("Open sample.cloud/midi")) Later([] { platform::OpenUrl("https://sample.cloud/midi"); });
        return;
    }

    ImGui::Spacing();
    const float left = ImGui::GetCursorPosX(), right = left + ImGui::GetContentRegionAvail().x;
    const float gap = st.ItemSpacing.x * 0.5f;
    float x = left;
    for (const auto& r : kRoles)
    {
        const float w = ChipWidth(r.label, false);
        if (x > left && x + w <= right) ImGui::SameLine(0, gap);
        else x = left;
        if (Chip((std::string("##role") + r.value).c_str(), r.label, false, f.role == r.value)) f.role = r.value;
        x += w + gap;
    }
    ImGui::Spacing();
    ChoiceCombo("##scale", kScales, f.scale, half);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(half);
    if (ImGui::BeginCombo("##bars", f.bars ? ("Up to " + BarsText(f.bars)).c_str() : "Any length"))
    {
        for (const int b : kBarChoices)
            if (ImGui::Selectable(b ? ("Up to " + BarsText(b)).c_str() : "Any length", f.bars == b)) f.bars = b;
        ImGui::EndCombo();
    }
    ChoiceCombo("##voices", kVoices, f.voices, half);
    ImGui::SameLine();
    ChoiceCombo("##timing", kTimings, f.timing, half);
    std::string moves = "Any controllers";
    if (!f.controllers.empty())
    {
        moves.clear();
        for (const auto& c : f.controllers) moves += (moves.empty() ? "" : ", ") + std::string(LabelOf(kPatternControls, c));
    }
    ImGui::SetNextItemWidth(half * 2 + st.ItemSpacing.x);
    if (ImGui::BeginCombo("##controllers", moves.c_str(), ImGuiComboFlags_HeightLarge))
    {
        for (const auto& c : kPatternControls)
        {
            const auto it = std::find(f.controllers.begin(), f.controllers.end(), c.value);
            const bool on = it != f.controllers.end();
            if (!ImGui::Selectable(c.label, on, ImGuiSelectableFlags_DontClosePopups)) continue;
            if (on) f.controllers.erase(it);
            else f.controllers.push_back(c.value);
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("Patterns that move all of these controllers");
    ImGui::Checkbox("Rolled chords", &f.rolled);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("Held chords struck one note after another");
    PatternFilters none;
    none.query = f.query;
    none.mine = f.mine;
    if (f != none)
    {
        const float w = ImGui::CalcTextSize("Clear").x + st.FramePadding.x * 2;
        ImGui::SameLine(right - w);
        if (ImGui::Button("Clear")) f = none;
    }

    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("GENRES");
    ImGui::PopFont();
    BeginList("##genres", ImVec2(0, std::max(ImGui::GetTextLineHeightWithSpacing() * 4.0f, ImGui::GetContentRegionAvail().y)));
    if (FilterRow("any", "Any", -1, f.genre.empty())) f.genre.clear();
    bool found = f.genre.empty();
    const auto& used = f.mine ? v.ownGenres : v.libraryGenres;
    for (const auto& g : *v.patternGenres)
    {
        if (used && !used->count(g.id) && f.genre != g.id) continue;
        found |= f.genre == g.id;
        if (FilterRow(g.id.c_str(), (g.depth ? "    " : "") + g.label, -1, f.genre == g.id)) f.genre = f.genre == g.id ? std::string() : g.id;
    }
    if (!found && FilterRow("gsel", f.genre, -1, true)) f.genre.clear();
    ImGui::EndChild();
}

void EditorUi::DrawPatternList(const CloudSession::View& v, float height)
{
    const float bottom = ImGui::GetCursorPosY() + height;
    const bool mine = m_patternFilters.mine;
    if (SearchField("##pq", mine ? "Search your patterns" : "Search patterns: a name, a chord, a tag", m_patternQuery, sizeof m_patternQuery,
                    ImGui::GetContentRegionAvail().x))
    {
        m_patternFilters.query = m_patternQuery;
        m_patternQueryDirty = true;
        m_patternQueryChanged = std::chrono::steady_clock::now();
    }

    std::vector<std::shared_ptr<const Pattern>> list;
    bool loading = false;
    if (mine && v.account != CloudSession::Account::SignedIn)
    {
        DrawAccount(v, "see your own patterns");
        ImGui::SetCursorPosY(bottom + ImGui::GetStyle().ItemSpacing.y);
        return;
    }
    if (mine && v.ownPatternsLegacy)
    {
        if (!v.uploadConfigLoaded && !v.uploadConfigLoading && v.uploadConfigError.empty() && !v.uploadNeedsSignIn) m_plugin.Cloud().LoadUploadConfig();
        const std::string q = Lower(m_patternQuery);
        for (const auto& p : OwnPatterns(v))
            if (q.empty() || Lower(p->name).find(q) != std::string::npos) list.push_back(p);
        loading = v.uploadConfigLoading;
        if (!v.uploadConfigError.empty())
        {
            ImGui::TextColored(ColV(Th().error), "%s", v.uploadConfigError.c_str());
            if (v.uploadConfigRetryable)
            {
                ImGui::SameLine();
                if (RetryButton("own", m_uploadConfigRetry)) m_plugin.Cloud().LoadUploadConfig();
            }
        }
        else if (v.uploadNeedsSignIn)
        {
            ImGui::TextDisabled("This needs a new sign-in.");
            ImGui::SameLine();
            if (ImGui::SmallButton("Sign in again")) m_plugin.Cloud().SignInForUploads();
        }
        else if (list.empty() && v.uploadConfigLoaded && !loading)
            ImGui::TextDisabled(q.empty() ? "No patterns of your own yet: make one on sample.cloud." : "No patterns found");
    }
    else
    {
        const bool these = v.patternFilters.mine == mine; // else the request for them is about to go
        if (these) list = *v.patterns;
        loading = v.patternsLoading || !these;
        if (!v.patternsError.empty())
        {
            ImGui::TextColored(ColV(Th().error), "%s", v.patternsError.c_str());
            if (v.patternsRetryable)
            {
                ImGui::SameLine();
                if (RetryButton("patterns", m_patternsRetry)) m_plugin.Cloud().LoadPatterns(m_patternsSearched, v.patternsErrorMore);
            }
        }
        else if (list.empty() && v.patternsLoaded && !loading)
        {
            PatternFilters none;
            none.mine = true;
            if (v.patternFilters != none) ImGui::TextDisabled("No patterns found");
            else
            {
                ImGui::TextDisabled("No patterns of your own yet: upload .mid files on sample.cloud. Only you see them.");
                if (ImGui::Button("Open sample.cloud/midi")) Later([] { platform::OpenUrl("https://sample.cloud/midi"); });
            }
        }
    }
    if (loading && list.empty()) ImGui::TextDisabled("Loading...");

    // SCC_EDITOR_PATTERN=<n>: the n-th pattern plays once there is a list and a synth (tests of the whole path)
    if (m_devPattern >= 0 && size_t(m_devPattern) < list.size() && m_plugin.Hosted())
    {
        const auto p = list[size_t(m_devPattern)];
        m_devPattern = -1;
        Later([this, p] { PickPattern(p); });
    }

    const auto& picked = m_plugin.Patterns().pattern;
    const float tableH = bottom - ImGui::GetCursorPosY();
    if (!list.empty() && tableH > ImGui::GetFrameHeight() * 2.0f &&
        ImGui::BeginTable("##patterns", 5,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_Resizable |
                              ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX,
                          ImVec2(0, tableH)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        if (std::exchange(m_patternsToTop, false)) ImGui::SetScrollY(0.0f); // another list
        ImGui::TableSetupColumn("Pattern", ImGuiTableColumnFlags_WidthStretch, 2.6f);
        ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableSetupColumn("BPM", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn("Bars", ImGuiTableColumnFlags_WidthStretch, 0.6f);
        ImGui::TableSetupColumn("Chords", ImGuiTableColumnFlags_WidthStretch, 2.6f);
        ImGui::TableHeadersRow();
        for (const auto& p : list)
        {
            ImGui::PushID(p->id.c_str());
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const bool on = picked && picked->id == p->id;
            if (ImGui::Selectable("##row", on, ImGuiSelectableFlags_SpanAllColumns)) PickPattern(p);
            const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) DragPattern(p);
            ImGui::SameLine(0, 0);
            const bool playing = on && m_plugin.PatternPlaying();
            ImGui::TextColored(ColV(playing ? Th().accentText : Th().text), "%s", p->name.c_str());
            if (!p->role.empty())
            {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", LabelOf(kRoles, p->role));
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(KeyName(p->tonic, p->scale).c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(BpmText(p->bpm).c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%d", p->bars);
            ImGui::TableSetColumnIndex(4);
            ImGui::TextDisabled("%s", PlainDashes(p->chords).c_str());
            if (hovered && !m_draggingOut)
            {
                std::string tip;
                const auto line = [&](const std::string& s) {
                    if (!s.empty()) tip += (tip.empty() ? "" : "\n") + s;
                };
                line(PlainDashes(p->chords));
                std::string about = p->timing.empty() ? std::string() : LabelOf(kTimings, p->timing);
                if (p->swingGrid) about += " " + std::to_string(p->swingPercent) + "%";
                if (p->rolled) about += (about.empty() ? "" : ", ") + std::string("rolled chords");
                for (const auto& c : p->controllers) about += (about.empty() ? "" : ", ") + Lower(LabelOf(kPatternControls, c));
                line(about);
                line(playing ? "Click to stop. Drag it into the DAW as MIDI." : "Click to play. Drag it into the DAW as MIDI.");
                ImGui::SetTooltip("%s", tip.c_str());
            }
            ImGui::PopID();
        }
        if (v.patternsMore && !(mine && v.ownPatternsLegacy))
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (loading) ImGui::TextDisabled("Loading...");
            else if (ImGui::SmallButton("Show more")) m_plugin.Cloud().LoadPatterns(m_patternsSearched, true);
        }
        ImGui::EndTable();
    }
    ImGui::SetCursorPosY(bottom + ImGui::GetStyle().ItemSpacing.y);
}

bool EditorUi::PatternStripNarrow() const { return ImGui::GetContentRegionAvail().x < 580.0f * m_scale; }

float EditorUi::PatternStripHeight() const
{
    const ImGuiStyle& st = ImGui::GetStyle();
    const int rows = PatternStripNarrow() ? 3 : 2;
    return ImGui::GetFrameHeight() * float(rows) + 46.0f * m_scale + st.ItemSpacing.y * float(rows) + st.WindowPadding.y * 2;
}

void EditorUi::DrawPatternStrip(float height)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    const bool narrow = PatternStripNarrow(); // then octave and roll have a line of their own
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ColV(Th().panel));
    ImGui::BeginChild("##patstrip", ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    const auto p = m_plugin.Patterns().pattern;
    const float width = ImGui::GetContentRegionAvail().x;
    if (!p)
    {
        ImGui::TextWrapped("%s", m_plugin.Hosted() ? "Click a pattern: it loops through the synth, and goes on while you step through presets."
                                                   : "Load a synth, then click a pattern: it loops through the synth, and goes on while you step through presets.");
        ImGui::EndChild();
        return;
    }
    PatternSettings s = m_plugin.Patterns().settings;
    const bool drums = p->role == "drums";
    const bool playing = m_plugin.PatternPlaying();
    const auto play = s.For(*p);

    // the pattern: play, name, what plays now
    const float h = ImGui::GetFrameHeight();
    if (ToggleButton("##stripplay", playing, ImVec2(h, h))) TogglePattern();
    DrawPlayIcon(playing, Col(playing ? Th().accentText : Th().text));
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    const char* dragText = "Drag to the DAW";
    const float dragW = ImGui::CalcTextSize(dragText).x + st.FramePadding.x * 2;
    const float textEnd = width - dragW - st.ItemSpacing.x;
    const std::string name = Ellipsize(p->name, std::max(40.0f, textEnd - ImGui::GetCursorPosX()));
    ImGui::TextUnformatted(name.c_str());
    ImGui::SameLine();
    const bool asleep = playing && !m_plugin.PatternHeard() && std::chrono::steady_clock::now() - m_patternSince > std::chrono::milliseconds(1500);
    std::string about = !m_patternError.empty() ? m_patternError
                        : asleep               ? std::string("Waiting for the DAW: press play in it.")
                                               : PlainDashes(TransposedChords(*p, play.transpose));
    if (about.empty()) about = PlayedKey(*p);
    const float room = textEnd - ImGui::GetCursorPosX() + st.WindowPadding.x;
    if (room > 30.0f * m_scale) ImGui::TextColored(ColV(m_patternError.empty() ? Th().textDim : Th().error), "%s", Ellipsize(about, room).c_str());
    ImGui::SameLine(st.WindowPadding.x + width - dragW);
    ImGui::Button(dragText, ImVec2(dragW, 0));
    const auto dragSource = [&] {
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) DragPattern(p);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && !m_draggingOut)
            ImGui::SetTooltip("Drag it onto a track: a MIDI clip of %s at %s BPM%s", BarsText(p->bars).c_str(), BpmText(m_plugin.PatternTempo()).c_str(),
                              PlayedKey(*p).empty() ? "" : (", " + PlayedKey(*p)).c_str());
    };
    dragSource();

    // SCC_EDITOR_DRAG: the picked pattern once, as if dragged (without a button held nothing is dropped)
    if (m_devDrag && playing)
    {
        m_devDrag = false;
        DragPattern(p);
    }

    // its notes, as they play
    const ImVec2 size(width, 46.0f * m_scale);
    ImGui::InvisibleButton("##notes", size);
    dragSource();
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, Col(Th().bg), 4.0f * m_scale);
    const auto notes = PlayedNotes(*p, play);
    const float ticks = float(p->Ticks());
    for (int bar = 1; bar < p->bars; ++bar)
    {
        const float x = a.x + size.x * float(bar * p->BarTicks()) / ticks;
        dl->AddLine(ImVec2(x, a.y), ImVec2(x, b.y), Col(Th().border));
    }
    if (!notes.empty())
    {
        int low = 127, high = 0;
        for (const auto& n : notes) low = std::min(low, n.note), high = std::max(high, n.note);
        const int middle = (low + high) / 2; // a bass on two notes is a line, not two blocks
        low = std::min(low, middle - 5), high = std::max(high, middle + 6);
        const float pad = 3.0f * m_scale, row = (size.y - 2 * pad) / float(high - low + 1);
        const float at = playing ? float(m_plugin.PatternPosition()) * ticks : -1.0f;
        for (const auto& n : notes)
        {
            const float x0 = a.x + size.x * float(n.at) / ticks, x1 = std::max(x0 + 1.5f * m_scale, a.x + size.x * float(n.at + n.length) / ticks - 1.0f);
            const float y = a.y + pad + row * float(high - n.note);
            const bool sounds = at >= float(n.at) && at < float(n.at + n.length);
            dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + std::max(1.5f * m_scale, row - 0.5f)), Col(sounds ? Th().text : Th().accent), 1.0f);
        }
        if (at >= 0.0f) dl->AddLine(ImVec2(a.x + size.x * at / ticks, a.y), ImVec2(a.x + size.x * at / ticks, b.y), Col(Th().text), std::max(1.0f, m_scale));
    }

    // tempo, key, octave, roll
    const double daw = m_plugin.DawTempo();
    const float field = 74.0f * m_scale;
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("BPM");
    ImGui::SameLine();
    const bool follow = s.followDaw && daw > 0.0;
    float bpm = float(m_plugin.PatternTempo());
    ImGui::BeginDisabled(follow);
    ImGui::SetNextItemWidth(field);
    if (ImGui::DragFloat("##bpm", &bpm, 0.25f, 20.0f, 300.0f, "%.4g", ImGuiSliderFlags_AlwaysClamp)) s.bpm = bpm;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(follow ? "The DAW's tempo" : "Drag to change, double-click to type. Right-click: the pattern's own tempo.");
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) s.bpm = 0.0;
    ImGui::EndDisabled();
    if (daw > 0.0)
    {
        ImGui::SameLine();
        ImGui::Checkbox("DAW", &s.followDaw);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("Play at the DAW's tempo, and in time with its song while that runs");
    }
    ImGui::SameLine(0, st.ItemSpacing.x * 2);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Key");
    ImGui::SameLine();
    ImGui::BeginDisabled(drums);
    const std::string written = p->tonic < 0 ? std::string("As written") : KeyName(p->tonic, p->scale) + " (as written)";
    const auto keyText = [&](int tonic) { return p->tonic < 0 ? ShiftText(tonic) : KeyName(tonic, p->scale); };
    ImGui::SetNextItemWidth(118.0f * m_scale);
    if (ImGui::BeginCombo("##key", drums ? "Drums" : s.tonic < 0 ? (p->tonic < 0 ? written : KeyName(p->tonic, p->scale)).c_str() : keyText(s.tonic).c_str(),
                          ImGuiComboFlags_HeightLargest))
    {
        if (ImGui::Selectable(written.c_str(), s.tonic < 0)) s.tonic = -1;
        for (int t = 0; t < 12; ++t)
            if (ImGui::Selectable(keyText(t).c_str(), s.tonic == t)) s.tonic = t;
        ImGui::EndCombo();
    }
    if (!narrow) ImGui::SameLine(0, st.ItemSpacing.x * 2);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled(s.octave ? "Octave %+d" : "Octave", s.octave);
    ImGui::SameLine();
    if (ImGui::Button("-##oct", ImVec2(h, 0))) s.octave = std::max(-3, s.octave - 1);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("An octave down");
    ImGui::SameLine(0, 2.0f * m_scale);
    if (ImGui::Button("+##oct", ImVec2(h, 0))) s.octave = std::min(3, s.octave + 1);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("An octave up");
    ImGui::EndDisabled();
    if (p->rolled)
    {
        ImGui::SameLine(0, st.ItemSpacing.x * 2);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Roll");
        ImGui::SameLine();
        float roll = float(s.roll);
        ImGui::SetNextItemWidth(std::max(50.0f * m_scale, std::min(110.0f * m_scale, ImGui::GetContentRegionAvail().x)));
        if (ImGui::SliderFloat("##roll", &roll, 0.0f, float(kMaxRoll), roll <= 0.0f ? "off" : "x%.2f", ImGuiSliderFlags_AlwaysClamp)) s.roll = roll;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("How slowly the notes of a chord follow each other. Right-click: as written.");
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) s.roll = 1.0;
    }
    if (s != m_plugin.Patterns().settings) m_plugin.SetPatternSettings(s);
    ImGui::EndChild();
}

void EditorUi::OpenGetSynths()
{
    m_page = Page::GetSynths;
    Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
}

void EditorUi::WatchInstallers()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - m_installerScan < std::chrono::seconds(10)) return;
    m_installerScan = now;
    for (const auto& [slug, state] : SynthInstaller::Instance().Read())
        if (state.stage == SynthInstaller::Stage::Opened && !m_installedSlugs.count(slug))
        {
            PluginRegistry::Instance().Scan(true);
            return;
        }
}

void EditorUi::DrawGetSynths(const CloudSession::View& v)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, ImGui::GetCursorPosY() + st.WindowPadding.y));
    ImGui::BeginChild("##get-synths", ImVec2(ImGui::GetContentRegionAvail().x - st.WindowPadding.x, ImGui::GetContentRegionAvail().y - st.WindowPadding.y),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
    ImGui::PushFont(m_fontTitle);
    ImGui::TextUnformatted("Get synths");
    ImGui::PopFont();
    ImGui::TextWrapped("Synths to play in Chameleon, the ones with the most presets on sample.cloud first. The free ones come straight from their authors' own "
                       "release pages, and Chameleon checks each download before it installs it.");
    if (!v.productsError.empty())
    {
        ImGui::TextColored(ColV(Th().error), "%s", v.productsError.c_str());
        if (v.productsRetryable)
        {
            ImGui::SameLine();
            if (RetryButton("products", m_productsRetry)) m_plugin.Cloud().LoadProducts();
        }
    }
    else if (v.productsLoading && v.products.empty())
        ImGui::TextDisabled("Loading the list...");

    // the ones Chameleon installs, then the ones to get from their sites; the most presets first
    std::vector<const PluginProduct*> order;
    for (const auto& p : v.products) order.push_back(&p);
    std::stable_sort(order.begin(), order.end(), [](const PluginProduct* a, const PluginProduct* b) { return a->presetCount > b->presetCount; });
    for (const bool direct : {true, false})
    {
        bool heading = false;
        for (const PluginProduct* p : order)
        {
            const bool installed = m_installedSlugs.count(p->slug) != 0;
            if (p->install.has_value() != direct || (!direct && (installed || p->website.empty()))) continue;
            if (!heading)
            {
                ImGui::Spacing();
                ImGui::Spacing();
                ImGui::PushFont(m_fontLabel);
                ImGui::TextDisabled(direct ? "FREE, INSTALLED FROM HERE" : "FROM THEIR OWN SITES");
                ImGui::PopFont();
                heading = true;
            }
            DrawGetSynth(*p, installed);
        }
    }
    ImGui::EndChild();
}

void EditorUi::DrawGetSynth(const PluginProduct& p, bool installed)
{
    using Stage = SynthInstaller::Stage;
    const ImGuiStyle& st = ImGui::GetStyle();
    const auto states = SynthInstaller::Instance().Read();
    const auto it = states.find(p.slug);
    const SynthInstaller::State* state = it != states.end() ? &it->second : nullptr;
    const bool busy = state && state->Busy();

    ImGui::PushID(p.slug.c_str());
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ColV(Th().panel));
    ImGui::BeginChild("##card", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY);
    ImGui::PopStyleColor();
    // the buttons' column on the right, the same width on every card
    const float buttonW = 118.0f * m_scale;
    const float textW = ImGui::GetContentRegionAvail().x - buttonW - st.ItemSpacing.x * 2;
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - buttonW, top = ImGui::GetCursorPosY();

    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + textW);
    ImGui::TextUnformatted(p.name.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("by %s", p.vendor.c_str());
    if (installed)
    {
        ImGui::SameLine();
        ImGui::TextColored(ColV(Th().ok), "Installed");
    }
    if (!p.tagline.empty()) ImGui::TextWrapped("%s", p.tagline.c_str());
    // The last line says what goes on, so that the card keeps its height and the buttons their place.
    ImGui::PushFont(m_fontSmall);
    if (busy)
    {
        if (state->stage == Stage::Downloading)
            ImGui::Text("Downloading: %.1f of %.1f MB", double(state->done) / 1e6, double(state->total) / 1e6);
        else
            ImGui::TextUnformatted(state->stage == Stage::Installing ? "Installing..." : "Waiting for the one before it");
    }
    else if (state && state->stage == Stage::Failed && !installed)
        ImGui::TextColored(ColV(Th().error), "%s", state->error.c_str());
    else if (state && state->stage == Stage::Opened && !installed)
        ImGui::TextColored(ColV(Th().warn), "Its installer is open. Finish there: Chameleon finds the synth by itself.");
    else
    {
        std::string about = p.presetCount > 0 ? std::to_string(p.presetCount) + (p.presetCount == 1 ? " preset" : " presets") : std::string();
        if (p.install)
        {
            char size[32];
            std::snprintf(size, sizeof size, "%.0f MB", double(p.install->Size()) / 1e6);
            for (const std::string& part : {"version " + p.install->version, p.install->license, std::string(size)})
                if (!part.empty()) about += (about.empty() ? "" : "  |  ") + part;
        }
        ImGui::TextDisabled("%s", about.c_str());
    }
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();

    ImGui::SetCursorPos(ImVec2(right, top));
    ImGui::BeginGroup();
    const ImVec2 size(buttonW, 0);
    if (busy)
    {
        ImGui::BeginDisabled(state->stage == Stage::Installing);
        if (ImGui::Button("Cancel", size)) SynthInstaller::Instance().Cancel(p.slug);
        ImGui::EndDisabled();
    }
    else if (installed)
    {
        if (p.presetCount != 0 && ImGui::Button("Show presets", size))
        {
            m_productFilter = p.slug;
            m_hostedOnly = false;
            m_page = Page::Browser;
        }
    }
    else if (p.install)
    {
        if (AccentButton(state && state->stage == Stage::Failed ? "Try again" : "Install", size)) SynthInstaller::Instance().Start(p.slug, *p.install);
        if (TipHovered())
            ImGui::SetTooltip(p.install->installer ? "Downloads the author's installer and opens it" : "Puts its CLAP and VST3 into your own plug-in folders");
    }
    if (!p.website.empty())
    {
        if (ImGui::Button("Website", size)) Later([url = p.website] { platform::OpenUrl(url.c_str()); });
        if (TipHovered()) ImGui::SetTooltip("%s", p.website.c_str());
    }
    ImGui::EndGroup();
    if (busy && state->stage != Stage::Waiting)
    {
        // along the card's lower edge
        const float part = state->stage == Stage::Installing ? 1.0f : state->total > 0 ? float(double(state->done) / double(state->total)) : 0.0f;
        const ImVec2 at = ImGui::GetWindowPos(), box = ImGui::GetWindowSize();
        const float h = 3.0f * m_scale;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(ImVec2(at.x, at.y + box.y - h), ImVec2(at.x + box.x, at.y + box.y), Col(Th().border));
        dl->AddRectFilled(ImVec2(at.x, at.y + box.y - h), ImVec2(at.x + box.x * std::min(part, 1.0f), at.y + box.y), Col(Th().accent));
    }
    ImGui::EndChild();
    ImGui::PopID();
}

void EditorUi::DrawNothingInstalled(const CloudSession::View& v)
{
    const auto snap = PluginRegistry::Instance().Read();
    ImGui::PushFont(m_fontTitle);
    ImGui::TextUnformatted(snap.scanning && !snap.scannedOnce ? "Looking for your plugins..." : "None of your synths has presets on sample.cloud yet");
    ImGui::PopFont();
    ImGui::Spacing();
    if (snap.scanning)
        ImGui::TextDisabled("Scanning %d of %d: %s", snap.done + 1, std::max(snap.total, 1), fs::u8path(snap.current).filename().u8string().c_str());
    ImGui::TextWrapped("Chameleon shows the presets of the synths installed on this computer. Several of them are free, and Chameleon can install them for you.");
    ImGui::Spacing();
    if (AccentButton("Get synths")) OpenGetSynths();
    if (v.productsLoading && v.products.empty()) ImGui::TextDisabled("Loading the list...");
    if (!v.productsError.empty())
    {
        ImGui::TextColored(ColV(Th().error), "%s", v.productsError.c_str());
        if (v.productsRetryable)
        {
            ImGui::SameLine();
            if (RetryButton("products", m_productsRetry)) m_plugin.Cloud().LoadProducts();
        }
    }
    ImGui::Spacing();
    ImGui::TextWrapped("Installed one in a folder Chameleon does not look in? Add the folder in Settings > Plugin folders.");
    if (ImGui::Button("Scan again")) PluginRegistry::Instance().Scan(true, true);
    ImGui::SameLine();
    if (ImGui::Button("See the plugins found"))
    {
        m_page = Page::Settings;
        m_settingsSection = SettingsSection::Plugins;
    }
}

void EditorUi::PickTag(const std::string& tag, bool exclude)
{
    if (HasTag(m_notTags, tag))
    {
        ToggleTag(m_notTags, tag); // either click takes it off
        return;
    }
    if (!exclude)
    {
        ToggleTag(m_tags, tag);
        return;
    }
    if (HasTag(m_tags, tag)) ToggleTag(m_tags, tag);
    m_notTags.push_back(tag);
}

void EditorUi::DrawFilterChips(float)
{
    if (m_author.empty() && m_category.empty() && m_tags.empty() && m_notTags.empty()) return;
    ImGui::PushFont(m_fontLabel);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("FILTERS");
    ImGui::PopFont();
    if (int(!m_author.empty()) + int(!m_category.empty()) + int(m_tags.size() + m_notTags.size()) > 1)
    {
        const char* clear = "Clear all";
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(clear).x - ImGui::GetStyle().FramePadding.x * 2);
        if (ImGui::SmallButton(clear))
        {
            m_author.clear();
            m_category.clear();
            m_tags.clear();
            m_notTags.clear();
            return;
        }
    }
    const float maxW = ImGui::GetContentRegionAvail().x;
    bool first = true;
    // one chip: its text cut to the sidebar's width; true when clicked (to take it off)
    auto chip = [&](const char* id, const std::string& text, const char* tip, bool struck = false) {
        const std::string shown = Ellipsize(text, maxW - ChipWidth(std::string(), true));
        ChipFlow(first, ChipWidth(shown, true));
        first = false;
        const bool clicked = Chip(id, shown, true, true, struck);
        if (TipHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("%s\nClick to take this filter off.", tip);
        return clicked;
    };
    if (!m_author.empty() && chip("##f-author", "by " + m_author, ("Presets by " + m_author).c_str())) m_author.clear();
    if (!m_category.empty() && chip("##f-category", m_category, ("The category " + m_category).c_str())) m_category.clear();
    for (size_t i = 0; i < m_tags.size(); ++i)
    {
        const std::string id = "##f-tag" + std::to_string(i);
        const std::string tag = m_tags[i];
        const bool clicked = chip(id.c_str(), "#" + tag, ("Presets tagged " + tag + "\n" + kExcludeHint + ": leave these presets out instead.").c_str());
        const bool exclude = ImGui::IsItemClicked(ImGuiMouseButton_Right) || (clicked && AltDown());
        if (clicked || exclude)
        {
            PickTag(tag, exclude);
            break;
        }
    }
    for (size_t i = 0; i < m_notTags.size(); ++i)
    {
        const std::string id = "##f-not" + std::to_string(i);
        const std::string tag = m_notTags[i];
        const bool clicked =
            chip(id.c_str(), "#" + tag, ("Presets tagged " + tag + " are left out\n" + kExcludeHint + ": show only these presets instead.").c_str(), true);
        const bool include = ImGui::IsItemClicked(ImGuiMouseButton_Right) || (clicked && AltDown());
        if (clicked || include)
        {
            ToggleTag(m_notTags, tag);
            if (include) m_tags.push_back(tag);
            break;
        }
    }
    ImGui::Spacing();
    ImGui::Spacing();
}

void EditorUi::DrawSidebar(const CloudSession::View& v, float width)
{
    DrawFilterChips(width);
    int64_t all = 0;
    for (const auto& [slug, n] : v.pluginCounts) all += n;
    const host::PluginDesc* bare = HostedWithoutPresets();
    if (m_hostedOnly && !bare && !m_synthLoading) m_hostedOnly = false; // unloaded, or replaced by a synth with presets
    std::string picked = "All installed";
    const int64_t none = v.pluginCountsKnown ? 0 : -1; // the count of a synth the counts leave out
    int64_t pickedCount = v.pluginCountsKnown ? all : -1;
    if (m_hostedOnly && bare) picked = bare->name, pickedCount = 0;
    for (const auto& p : m_installed)
        if (p.product.slug == m_productFilter)
        {
            const auto it = v.pluginCounts.find(m_productFilter);
            picked = p.product.name;
            pickedCount = it != v.pluginCounts.end() ? it->second : none;
        }
    DrawSynthsHeading(picked, pickedCount);
    if (!m_synthsFolded) DrawSynths(v, all, bare);

    ImGui::Spacing();
    // The categories and the tags side by side, each list with its own scroll: the rest of the
    // sidebar, or a few rows of it when the synths take it all (then the sidebar scrolls too).
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float colW = std::floor((ImGui::GetContentRegionAvail().x - gap) * 0.5f);
    const float rowH = ImGui::GetTextLineHeightWithSpacing(), top = ImGui::GetCursorPosY();
    const float colH = std::max(ImGui::GetContentRegionAvail().y, rowH * 6.0f);
    const float left = ImGui::GetCursorPosX();
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("CATEGORIES");
    ImGui::SameLine(left + colW + gap);
    ImGui::TextDisabled("TAGS");
    ImGui::PopFont();
    const float listH = std::max(rowH * 3.0f, colH - (ImGui::GetCursorPosY() - top));
    BeginList("##categories", ImVec2(colW, listH));
    DrawCategories(v);
    ImGui::EndChild();
    ImGui::SameLine(0.0f, gap);
    BeginList("##tags", ImVec2(0, listH));
    DrawTags(v);
    ImGui::EndChild();
}

void EditorUi::BeginList(const char* id, const ImVec2& size)
{
    // a sunken box with an edge: where the list ends, and whose scrollbar it is
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ColV(Th().bg));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ListPadding());
    ImGui::BeginChild(id, size, ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

ImVec2 EditorUi::ListPadding() const
{
    // half a row's gap: the first row's highlight meets the edge (FilterRow)
    return ImVec2(0.0f, std::floor(ImGui::GetStyle().ItemSpacing.y * 0.5f) + 1.0f);
}

void EditorUi::DrawSynthsHeading(const std::string& picked, int64_t count)
{
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight(), size = h * 0.42f;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, ImGui::GetStyle().ItemSpacing.y));
    const bool clicked = ImGui::Selectable("##synths-heading");
    ImGui::PopStyleVar();
    if (clicked)
    {
        m_synthsFolded = !m_synthsFolded;
        m_synthInView.clear(); // unfolded again, the list shows the picked one
        Settings s = GetSettings();
        s.synthsFolded = m_synthsFolded;
        SetSettings(s);
    }
    if (TipHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip(m_synthsFolded ? "Show the synths" : "Fold the synths: more room for categories and tags");
    // drawn over the row: an arrow, the heading, and what the folded list has picked
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 dim = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImVec2 c(at.x + size, at.y + h * 0.5f);
    if (m_synthsFolded)
        dl->AddTriangleFilled(ImVec2(c.x - size * 0.4f, c.y - size * 0.7f), ImVec2(c.x + size * 0.6f, c.y), ImVec2(c.x - size * 0.4f, c.y + size * 0.7f), dim);
    else
        dl->AddTriangleFilled(ImVec2(c.x - size * 0.7f, c.y - size * 0.4f), ImVec2(c.x + size * 0.7f, c.y - size * 0.4f), ImVec2(c.x, c.y + size * 0.6f), dim);
    float x = at.x + size * 2.0f + 4.0f * m_scale;
    ImGui::PushFont(m_fontLabel);
    dl->AddText(ImVec2(x, at.y + (h - ImGui::GetTextLineHeight()) * 0.5f), dim, "SYNTHS");
    x += ImGui::CalcTextSize("SYNTHS").x + ImGui::GetStyle().ItemSpacing.x;
    ImGui::PopFont();
    if (!m_synthsFolded) return;
    const std::string n = count >= 0 ? std::to_string(count) : std::string();
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const std::string shown = Ellipsize(picked, at.x + ImGui::GetContentRegionAvail().x - x - (n.empty() ? 0.0f : ImGui::CalcTextSize(n.c_str()).x + gap));
    dl->AddText(ImVec2(x, at.y), ImGui::GetColorU32(ImGuiCol_Text), shown.c_str());
    if (!n.empty()) dl->AddText(ImVec2(x + ImGui::CalcTextSize(shown.c_str()).x + gap, at.y), dim, n.c_str());
}

void EditorUi::DrawSynths(const CloudSession::View& v, int64_t all, const host::PluginDesc* bare)
{
    if (FilterRow("all", "All installed", v.pluginCountsKnown ? all : -1, m_productFilter.empty() && !m_hostedOnly))
    {
        m_productFilter.clear();
        m_hostedOnly = false;
    }
    // The synths scroll on their own once they would take more than some of the height: the
    // categories and the tags below stay in view.
    const float rowH = ImGui::GetTextLineHeightWithSpacing();
    const int rows = int(m_installed.size()) + (bare ? 1 : 0);
    const float listH = std::min(rowH * float(rows) + ListPadding().y * 2.0f, std::max(rowH * 3.0f, ImGui::GetContentRegionAvail().y * 0.42f));
    BeginList("##synths", ImVec2(0, listH));
    for (const auto& p : m_installed)
    {
        const auto it = v.pluginCounts.find(p.product.slug);
        if (FilterRow(("p" + p.product.slug).c_str(), p.product.name, it != v.pluginCounts.end() ? it->second : v.pluginCountsKnown ? 0 : -1, m_productFilter == p.product.slug))
        {
            m_productFilter = p.product.slug;
            m_hostedOnly = false;
        }
        if (m_productFilter == p.product.slug && m_synthInView != m_productFilter)
        {
            m_synthInView = m_productFilter; // once, so that the list can be scrolled away from it
            if (!ImGui::IsItemVisible()) ImGui::SetScrollHereY();
        }
        if (m_rowHovered)
        {
            std::string formats;
            for (const auto& d : p.plugins) formats += std::string(formats.empty() ? "" : ", ") + FormatLabel(d.format) + " " + d.version;
            ImGui::SetTooltip("%s by %s\nInstalled: %s", p.product.name.c_str(), p.product.vendor.c_str(), formats.c_str());
        }
    }
    // the loaded synth, which sample.cloud has no presets for
    if (bare)
    {
        if (FilterRow("hosted", bare->name, 0, m_hostedOnly))
        {
            m_productFilter.clear();
            m_hostedOnly = true;
        }
        if (m_rowHovered) ImGui::SetTooltip("Loaded now. sample.cloud has no presets for it yet.");
    }
    ImGui::EndChild();
    if (ImGui::Button("Get more synths", ImVec2(-FLT_MIN, 0))) OpenGetSynths();
    if (TipHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("Free synths with presets on sample.cloud, installed from here");

    // the synth picked in the list, when another one (or none) is loaded
    for (const auto& p : m_installed)
    {
        if (p.product.slug != m_productFilter) continue;
        const auto* h = m_plugin.Hosted();
        const InstalledProduct* hostedProduct = h ? ProductOf(m_installed, h->Desc()) : nullptr;
        if (hostedProduct && hostedProduct->product.slug == p.product.slug) break;
        if (const host::PluginDesc* d = PickPlugin(p, GetSettings().preferFormat))
        {
            ImGui::Spacing();
            const std::string label = Ellipsize("Load " + p.product.name, ImGui::GetContentRegionAvail().x - 2 * ImGui::GetStyle().FramePadding.x);
            if (ImGui::Button((label + "##load-synth").c_str(), ImVec2(-FLT_MIN, 0))) LoadSynth(*d);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Load %s without a preset (%s)", p.product.name.c_str(), FormatLabel(d->format));
        }
        break;
    }
}

bool EditorUi::FilterRow(const char* id, const std::string& name, int64_t count, bool selected, bool lit, bool struck, const char* tip)
{
    // the name cut so that its count always shows
    const std::string n = count >= 0 ? std::to_string(count) : std::string();
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float inset = 8.0f * m_scale; // of the text: the highlight runs from edge to edge
    const float room = ImGui::GetContentRegionAvail().x - inset * 2.0f - (n.empty() ? 0.0f : ImGui::CalcTextSize(n.c_str()).x + gap);
    const std::string shown = Ellipsize(name, room);
    const float left = ImGui::GetCursorPosX();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, ImGui::GetStyle().ItemSpacing.y));
    const bool clicked = ImGui::Selectable((std::string("##") + id + name).c_str(), selected);
    ImGui::PopStyleVar();
    m_rowHovered = ImGui::IsItemHovered();
    m_rowRightClicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);
    if ((shown != name || tip) && TipHovered(ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("%s%s%s", shown != name ? name.c_str() : "", shown != name && tip ? "\n" : "", tip ? tip : "");
    ImGui::SameLine(left + inset);
    if (lit)
    {
        const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRectFilled(lo, ImVec2(lo.x + 3.0f * m_scale, hi.y), ImGui::GetColorU32(ColV(Th().accent)));
    }
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::TextColored(ColV(struck ? Th().textDim : lit ? Th().accentText : Th().text), "%s", shown.c_str());
    if (struck) StrikeOut(at, shown);
    if (!n.empty())
    {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", n.c_str());
    }
    return clicked;
}

void EditorUi::DrawTags(const CloudSession::View& v)
{
    // the ones in use first, then the ones left out, then the most used; a click adds one to the
    // filter or takes it off, with Alt or the right button it leaves the tag's presets out
    std::vector<std::pair<std::string, int64_t>> tags(v.tagCounts.begin(), v.tagCounts.end());
    for (const auto& t : m_tags)
        if (std::none_of(tags.begin(), tags.end(), [&](const auto& x) { return Lower(x.first) == Lower(t); })) tags.push_back({t, v.searching ? -1 : 0});
    for (const auto& t : m_notTags)
        if (std::none_of(tags.begin(), tags.end(), [&](const auto& x) { return Lower(x.first) == Lower(t); })) tags.push_back({t, -1});
    std::sort(tags.begin(), tags.end(), [&](const auto& a, const auto& b) {
        const auto rank = [&](const std::string& t) { return HasTag(m_tags, t) ? 0 : HasTag(m_notTags, t) ? 1 : 2; };
        const int rankA = rank(a.first), rankB = rank(b.first);
        if (rankA != rankB) return rankA < rankB;
        return a.second != b.second ? a.second > b.second : Lower(a.first) < Lower(b.first);
    });
    if (tags.empty())
    {
        ImGui::SetCursorPosX(8.0f * m_scale);
        ImGui::TextDisabled("%s", v.searching ? "Loading..." : "None");
    }
    std::string toggled;
    bool exclude = false;
    const std::string leaveOut = std::string(kExcludeHint) + ": leave out the presets with this tag";
    for (const auto& [name, n] : tags)
    {
        const bool out = HasTag(m_notTags, name);
        const bool clicked = FilterRow("t", name, v.tagCountsPartial || out ? -1 : n, HasTag(m_tags, name), HasTag(m_hoveredTags, name), out,
                                       out ? "The presets with this tag are left out. Click to bring them back." : leaveOut.c_str());
        if (!clicked && !m_rowRightClicked) continue;
        toggled = name;
        exclude = m_rowRightClicked || AltDown();
    }
    if (!toggled.empty()) PickTag(toggled, exclude);
}

void EditorUi::DrawCategories(const CloudSession::View& v)
{
    if (FilterRow("any", "Any", -1, m_category.empty())) m_category.clear();
    std::vector<std::pair<std::string, int64_t>> cats(v.categoryCounts.begin(), v.categoryCounts.end());
    std::sort(cats.begin(), cats.end(), [](const auto& a, const auto& b) { return Lower(a.first) < Lower(b.first); });
    for (const auto& [name, n] : cats)
    {
        if (FilterRow("c", name, n, Lower(m_category) == Lower(name))) m_category = name;
    }
    if (!m_category.empty() && v.categoryCounts.find(m_category) == v.categoryCounts.end() && !v.searching)
    {
        FilterRow("csel", m_category, -1, true);
    }
}

void EditorUi::DrawAccount(const CloudSession::View& v, const char* why)
{
    using A = CloudSession::Account;
    if (v.account == A::SignedIn || v.account == A::Checking) return;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ColV(Th().panel2));
    ImGui::BeginChild("##account", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    if (v.account == A::SigningIn)
    {
        if (v.userCode.empty())
            ImGui::TextDisabled("Starting the sign-in...");
        else
        {
            ImGui::TextUnformatted("Confirm this code on sample.cloud:");
            ImGui::SameLine();
            ImGui::PushFont(m_fontTitle);
            ImGui::TextColored(ColV(Th().accentText), "%s", v.userCode.c_str());
            ImGui::PopFont();
            if (AccentButton("Open the sign-in page")) Later([url = v.verificationUrl] { platform::OpenUrl(url.c_str()); });
            ImGui::SameLine();
        }
        if (ImGui::Button("Cancel##signin")) m_plugin.Cloud().CancelSignIn();
    }
    else
    {
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Sign in to sample.cloud to %s (free).", why);
        ImGui::SameLine();
        if (AccentButton("Sign in")) m_plugin.Cloud().SignIn();
        if (!v.accountMessage.empty()) ImGui::TextColored(ColV(Th().error), "%s", v.accountMessage.c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void EditorUi::DrawResults(const CloudSession::View& v)
{
    m_hoveredTags.clear();
    const host::PluginDesc* bare = HostedWithoutPresets();
    if (m_hostedOnly && bare)
    {
        DrawNoPresets(*bare);
        return;
    }
    const float heartW = ImGui::GetFrameHeight();
    if (SearchField("##q", m_heartedOnly ? "Search the presets you hearted" : "Search presets", m_query, sizeof m_query,
                    ImGui::GetContentRegionAvail().x - heartW - ImGui::GetStyle().ItemSpacing.x))
    {
        m_queryDirty = true;
        m_queryChanged = std::chrono::steady_clock::now();
    }
    ImGui::SameLine();
    {
        // the hearted-only switch: a heart on a button, lit while on
        if (m_heartedOnly) ImGui::PushStyleColor(ImGuiCol_Button, ColV(Th().accentFill));
        const bool clicked = ImGui::Button("##hearted", ImVec2(heartW, heartW));
        if (m_heartedOnly) ImGui::PopStyleColor();
        const ImVec2 r0 = ImGui::GetItemRectMin();
        const float s = ImGui::GetTextLineHeight();
        DrawMarkIcon(ImGui::GetWindowDrawList(), ImVec2(r0.x + (heartW - s) * 0.5f, r0.y + (heartW - s) * 0.5f), s, kHeart,
                     Col(m_heartedOnly ? Th().error : Th().textDim));
        if (TipHovered(ImGuiHoveredFlags_ForTooltip))
            ImGui::SetTooltip(m_heartedOnly ? "Showing the presets you hearted. Click for all presets." :
                                              "Show only the presets you hearted (%d)", int(v.hearted.size()));
        if (clicked) m_heartedOnly = !m_heartedOnly;
    }
    if (m_heartedOnly && v.account != CloudSession::Account::SignedIn)
    {
        DrawAccount(v, "keep and find presets with hearts");
        return;
    }
    if (v.searching && v.results.empty())
        ImGui::TextDisabled("Searching...");
    else if (!v.searchError.empty())
    {
        ImGui::TextColored(ColV(Th().error), "%s", v.searchError.c_str());
        if (v.searchRetryable)
        {
            ImGui::SameLine();
            if (RetryButton("search", m_searchRetry))
            {
                if (!v.productsError.empty() && v.productsRetryable) m_plugin.Cloud().LoadProducts();
                m_plugin.Cloud().Search(m_searched, v.searchErrorMore);
            }
        }
    }
    else if (v.searched && v.results.empty())
        ImGui::TextDisabled(m_heartedOnly ? (v.hearted.empty() ? "No hearted presets yet. The heart on a preset's row keeps it here." :
                                                                  "None of the presets you hearted is here") :
                                            "No presets found");

    if (v.results.empty()) return;
    if (bare) ImGui::TextDisabled("%s is loaded. A preset here loads its own synth in place of it.", bare->name.c_str());
    const auto* hosted = m_plugin.Hosted();
    const InstalledProduct* hostedProduct = hosted ? ProductOf(m_installed, hosted->Desc()) : nullptr;
    // PadOuterX: without outer borders a table puts the first column's text right at its left edge
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX | ImGuiTableFlags_Sortable |
                                  ImGuiTableFlags_SortTristate;
    // A strip of fixed height under the table describes the preset under the mouse (or the loaded one),
    // so nothing floats over the neighbouring rows.
    const ImGuiStyle& style = ImGui::GetStyle();
    const float detailsH = ImGui::GetTextLineHeightWithSpacing() * 4.0f + style.WindowPadding.y * 2.0f;
    const float tableH = std::max(ImGui::GetFrameHeight() * 3.0f, ImGui::GetContentRegionAvail().y - detailsH - style.ItemSpacing.y);
    const samplecloud::Asset* hoveredAsset = nullptr;
    const samplecloud::Asset* currentAsset = nullptr;
    if (!ImGui::BeginTable("##results", 5, flags, ImVec2(0, tableH))) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    // A click on a header sorts by that column, the next one turns the order around, the third takes it
    // off. Without words to search the list is by title already, so there Preset starts from Z.
    const auto column = [&](const char* name, PresetSort sort, float weight) {
        ImGuiTableColumnFlags f = ImGuiTableColumnFlags_WidthStretch;
        if (!m_tableMade && m_sort == sort) // the sort of the last window
            f |= ImGuiTableColumnFlags_DefaultSort | (m_sortDescending ? ImGuiTableColumnFlags_PreferSortDescending : ImGuiTableColumnFlags_None);
        else if (sort == PresetSort::Title && m_searched.q.empty())
            f |= ImGuiTableColumnFlags_PreferSortDescending;
        ImGui::TableSetupColumn(name, f, weight);
    };
    column("Preset", PresetSort::Title, 3.0f);
    column("Synth", PresetSort::Synth, 1.4f);
    column("Category", PresetSort::Category, 1.4f);
    column("Author", PresetSort::Author, 1.6f);
    // the user's own like or dislike and heart, as a reminder: rating is on the loaded preset (top bar)
    ImGui::TableSetupColumn("##marks", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoSort,
                            ImGui::GetTextLineHeight() * 2 + ImGui::GetStyle().ItemSpacing.x);
    ImGui::TableHeadersRow();
    m_tableMade = true;
    if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs && specs->SpecsDirty)
    {
        // the server sorts: the list here is only its first pages (UpdateSearch asks for the new order)
        static constexpr PresetSort kColumns[] = {PresetSort::Title, PresetSort::Synth, PresetSort::Category, PresetSort::Author};
        const ImGuiTableColumnSortSpecs* by = specs->SpecsCount > 0 && specs->Specs[0].ColumnIndex < 4 ? &specs->Specs[0] : nullptr;
        const PresetSort sort = by ? kColumns[by->ColumnIndex] : PresetSort::Default;
        const bool descending = by && by->SortDirection == ImGuiSortDirection_Descending;
        if (sort != m_sort || descending != m_sortDescending) ImGui::SetScrollY(0.0f);
        m_sort = sort;
        m_sortDescending = descending;
        specs->SpecsDirty = false;
    }
    // SCC_EDITOR_SELECT=<n>: the n-th result stands for the loaded preset (screenshots)
    const std::string& current = m_devSelect >= 0 && size_t(m_devSelect) < v.results.size() ? v.results[size_t(m_devSelect)].id
                                                                                             : m_plugin.Preset().assetId;
    for (const auto& a : v.results)
    {
        const PresetMeta m = MetaOf(a);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        const bool selected = !current.empty() && a.id == current;
        if (ImGui::Selectable((a.title + "##" + a.id).c_str(), selected, ImGuiSelectableFlags_SpanAllColumns) && !v.installing) GetPreset(a);
        if (m_devRowMenu >= 0 && size_t(m_devRowMenu) == size_t(&a - v.results.data()))
        {
            ImGui::OpenPopup(ImGui::GetItemID());
            m_devRowMenu = -1;
        }
        if (m_devDelete >= 0 && size_t(m_devDelete) == size_t(&a - v.results.data()) && v.mine.count(a.id))
        {
            m_deleteAsk = DeleteAsk{a.id, a.title, m.productName, v.mine.at(a.id).IsPublic(), v.deleted};
            m_devDelete = -1;
        }
        if (ImGui::BeginPopupContextItem())
        {
            if (ImGui::MenuItem("Open on sample.cloud")) Later([url = CloudSession::AssetPageUrl(a.id)] { platform::OpenUrl(url.c_str()); });
            if (CanTag(v) && ImGui::MenuItem("Your tags...")) AskTags(v, a.id, a.title);
            const std::vector<std::string> tags = AllTags(v, a);
            if (!m.author.empty() || !m.category.empty() || !tags.empty()) ImGui::Separator();
            // a filter in use has its check mark here: choosing it again takes it off
            if (!m.author.empty())
            {
                const bool on = Lower(m_author) == Lower(m.author);
                if (ImGui::MenuItem(("Filter by author: " + m.author).c_str(), nullptr, on)) m_author = on ? std::string() : m.author;
            }
            if (!m.category.empty())
            {
                const bool on = Lower(m_category) == Lower(m.category);
                if (ImGui::MenuItem(("Filter by category: " + m.category).c_str(), nullptr, on)) m_category = on ? std::string() : m.category;
            }
            if (!tags.empty() && ImGui::BeginMenu("Filter by tag"))
            {
                for (const auto& t : tags)
                    if (ImGui::MenuItem(t.c_str(), nullptr, HasTag(m_tags, t))) PickTag(t, false);
                ImGui::EndMenu();
            }
            if (!tags.empty() && ImGui::BeginMenu("Leave out a tag"))
            {
                for (const auto& t : tags)
                    if (ImGui::MenuItem(t.c_str())) PickTag(t, true);
                ImGui::EndMenu();
            }
            if (const auto own = v.mine.find(a.id); own != v.mine.end())
            {
                ImGui::Separator();
                if (ImGui::MenuItem("Delete...", nullptr, false, v.deletingId.empty()))
                    m_deleteAsk = DeleteAsk{a.id, a.title, m.productName, own->second.IsPublic(), v.deleted};
            }
            ImGui::EndPopup();
        }
        if (ImGui::IsItemHovered() || (m_devHover >= 0 && size_t(m_devHover) == size_t(&a - v.results.data()))) hoveredAsset = &a;
        if (selected) currentAsset = &a;
        ImGui::TableSetColumnIndex(1);
        ImGui::TextDisabled("%s", m.productName.c_str());
        ImGui::TableSetColumnIndex(2);
        ImGui::TextUnformatted(m.category.c_str());
        ImGui::TableSetColumnIndex(3);
        ImGui::TextDisabled("%s", m.author.c_str());
        ImGui::TableSetColumnIndex(4);
        DrawRowMarks(v, a.id);
    }
    if (v.hasMore)
    {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (v.searching)
            ImGui::TextDisabled("Loading...");
        else if (ImGui::SmallButton("Show more")) m_plugin.Cloud().Search(m_searched, true);
    }
    ImGui::EndTable();

    if (hoveredAsset) m_hoveredTags = AllTags(v, *hoveredAsset); // the tag list shows them on the next frame
    const samplecloud::Asset* shown = hoveredAsset ? hoveredAsset : currentAsset;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ColV(Th().panel2));
    ImGui::BeginChild("##details", ImVec2(0, detailsH), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    // The loaded preset's like, dislike and heart, at the top right while the strip is about it:
    // only a preset one has heard gets rated.
    const std::string& loadedId = current;
    const bool marks = !loadedId.empty() && !hoveredAsset && !v.installing;
    if (marks)
    {
        const ImVec2 back = ImGui::GetCursorPos();
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - MarksWidth());
        DrawMarks(v, loadedId);
        ImGui::SetCursorPos(back);
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x - MarksWidth() - 12.0f * m_scale);
    }
    // the shown preset's tags along the bottom of the strip, as chips that filter by them; the text
    // above stops short of them
    float textBottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
    const std::vector<std::string> shownTags = shown ? AllTags(v, *shown) : std::vector<std::string>();
    const bool canTag = shown && CanTag(v);
    if (!shownTags.empty() || canTag)
    {
        const ImGuiStyle& st = ImGui::GetStyle();
        const float chipH = ImGui::GetTextLineHeight() + st.FramePadding.y;
        const char* const addTag = "+ Tag";
        const float gap = st.ItemSpacing.x * 0.5f;
        // the marks are on the top line; the button that adds a tag keeps its place at the end
        const float right = ImGui::GetWindowContentRegionMax().x - (canTag ? ChipWidth(addTag, false) + gap : 0.0f);
        const ImVec2 back = ImGui::GetCursorPos();
        ImGui::SetCursorPosY(ImGui::GetWindowSize().y - st.WindowPadding.y - chipH);
        textBottom = ImGui::GetCursorScreenPos().y - st.ItemSpacing.y * 0.5f;
        float x = ImGui::GetCursorPosX();
        // when not all fit, "+N" for the rest needs its place too
        float all = x - gap;
        for (const auto& t : shownTags) all += gap + ChipWidth(t, HasTag(m_tags, t));
        const float moreW = ImGui::CalcTextSize(("+" + std::to_string(shownTags.size())).c_str()).x;
        const float tagsRight = all <= right ? right : right - moreW - gap;
        for (size_t i = 0; i < shownTags.size(); ++i)
        {
            const std::string& t = shownTags[i];
            const bool own = !HasTag(shown->tags, t);
            const bool on = HasTag(m_tags, t);
            const float w = ChipWidth(t, on);
            if (x + w > tagsRight)
            {
                ImGui::SetCursorPosX(x);
                const std::string more = "+" + std::to_string(shownTags.size() - i);
                const float y = ImGui::GetCursorPosY();
                ImGui::SetCursorPosY(y + st.FramePadding.y * 0.5f); // on the line of the chips' text
                ImGui::PushTextWrapPos(-1.0f);                      // the marks' wrapping is for the text above
                ImGui::TextDisabled("%s", more.c_str());
                ImGui::PopTextWrapPos();
                if (TipHovered(ImGuiHoveredFlags_ForTooltip))
                {
                    std::string rest;
                    for (size_t k = i; k < shownTags.size(); ++k) rest += (rest.empty() ? "" : ", ") + shownTags[k];
                    ImGui::SetTooltip("%s", rest.c_str());
                }
                ImGui::SameLine(0, 0);
                ImGui::SetCursorPosY(y);
                x = ImGui::GetCursorPosX() + gap;
                break;
            }
            ImGui::SetCursorPosX(x);
            const bool clicked = Chip(("##tag" + std::to_string(i)).c_str(), t, on, on, false, own);
            const bool exclude = ImGui::IsItemClicked(ImGuiMouseButton_Right) || (clicked && AltDown());
            if (clicked || exclude) PickTag(t, exclude);
            if (TipHovered(ImGuiHoveredFlags_ForTooltip))
                ImGui::SetTooltip(on ? "%sClick to take the filter by %s off\n%s: leave these presets out" : "%sShow only the presets tagged %s\n%s: leave them out",
                                  own ? "Your own tag\n" : "", t.c_str(), kExcludeHint);
            ImGui::SameLine(0, 0);
            x = ImGui::GetCursorPosX() + gap;
        }
        if (canTag)
        {
            ImGui::SetCursorPosX(x);
            if (Chip("##addtag", addTag, false, false)) AskTags(v, shown->id, shown->title);
            if (TipHovered(ImGuiHoveredFlags_ForTooltip))
                ImGui::SetTooltip("%s", v.account == CloudSession::Account::SignedIn ? "Your own tags on this preset, only for you" : "Sign in to sample.cloud to tag presets");
            ImGui::SameLine(0, 0);
        }
        ImGui::NewLine();
        ImGui::SetCursorPos(back);
    }
    ImGui::PushClipRect(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, textBottom), true);
    if (!shown && marks)
        ImGui::TextDisabled("%s is loaded. Like it, dislike it or keep it with a heart.", m_plugin.Preset().title.c_str());
    else if (!shown)
        ImGui::TextDisabled("Point at a preset to read its description here.");
    else
    {
        const PresetMeta m = MetaOf(*shown);
        // a preset of another synth swaps the loaded one out
        if (hosted && !m.productName.empty() && (!hostedProduct || hostedProduct->product.slug != m.productSlug))
            ImGui::TextColored(ColV(Th().accentText), "Loads %s in place of %s", m.productName.c_str(), hosted->Desc().name.c_str());
        if (shown->description.empty())
            ImGui::TextDisabled("%s has no description.", shown->title.c_str());
        else
        {
            // blank lines between paragraphs only cost height in a strip this small
            std::string text = shown->description;
            for (size_t at; (at = text.find("\n\n")) != std::string::npos;) text.erase(at, 1);
            ImGui::TextWrapped("%s", text.c_str());
        }
    }
    ImGui::PopClipRect();
    if (marks) ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

bool EditorUi::MarkButton(const char* id, int icon, bool on, const char* tip)
{
    const float s = ImGui::GetTextLineHeight();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(s, s));
    const bool hovered = ImGui::IsItemHovered();
    // opaque colors: the shapes of an icon overlap, and a translucent fill would show the seams
    const ImU32 col = on ? Col(icon == kHeart ? Th().error : Th().accent) :
                      hovered ? Col(Th().text) :
                                MixCol(Th().panel, Th().textDim, 0.5f);
    DrawMarkIcon(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), s, icon, col);
    if (tip && TipHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("%s", tip);
    return clicked;
}

float EditorUi::MarksWidth() const { return ImGui::GetTextLineHeight() * 3 + ImGui::GetStyle().ItemSpacing.x * 2; }

void EditorUi::DrawMarks(const CloudSession::View& v, const std::string& assetId)
{
    const bool signedIn = v.account == CloudSession::Account::SignedIn;
    const auto it = v.votes.find(assetId);
    const int vote = it == v.votes.end() ? 0 : it->second;
    const bool heart = v.hearted.count(assetId) > 0;
    // signed out, a click signs in first
    auto act = [&](const std::function<void()>& f) {
        if (signedIn)
            f();
        else if (v.account == CloudSession::Account::SignedOut)
            m_plugin.Cloud().SignIn();
    };
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    if (MarkButton("##like", kLike, vote > 0,
                   !signedIn ? "Sign in to sample.cloud to like presets" : vote > 0 ? "You like it. Click to take the like back." : "Like this preset"))
        act([&] { m_plugin.Cloud().SetVote(assetId, vote > 0 ? 0 : 1); });
    ImGui::SameLine(0, gap);
    if (MarkButton("##dislike", kDislike, vote < 0,
                   !signedIn ? "Sign in to sample.cloud to dislike presets" : vote < 0 ? "You dislike it. Click to take it back." :
                                                                            "Dislike: a poor or broken preset"))
        act([&] { m_plugin.Cloud().SetVote(assetId, vote < 0 ? 0 : -1); });
    ImGui::SameLine(0, gap);
    if (MarkButton("##heart", kHeart, heart,
                   !signedIn ? "Sign in to sample.cloud to keep presets with a heart" : heart ? "Hearted. Click to take the heart off." :
                                                                                       "Heart: keep it in your favorites"))
        act([&] { m_plugin.Cloud().SetHeart(assetId, !heart); });
}

void EditorUi::DrawRowMarks(const CloudSession::View& v, const std::string& assetId)
{
    const auto it = v.votes.find(assetId);
    const int vote = it == v.votes.end() ? 0 : it->second;
    const bool heart = v.hearted.count(assetId) > 0;
    if (!vote && !heart) return;
    const float s = ImGui::GetTextLineHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImU32 dim = MixCol(Th().panel, Th().textDim, 0.75f);
    if (vote) DrawMarkIcon(dl, at, s, vote > 0 ? kLike : kDislike, dim);
    if (heart) DrawMarkIcon(dl, ImVec2(at.x + s + ImGui::GetStyle().ItemSpacing.x, at.y), s, kHeart, MixCol(Th().panel, Th().error, 0.8f));
    ImGui::Dummy(ImVec2(s * 2 + ImGui::GetStyle().ItemSpacing.x, s));
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s%s%s", vote > 0 ? "You like it" : vote < 0 ? "You dislike it" : "", vote && heart ? ", hearted" : heart ? "Hearted" : "",
                          ". Load it to change that.");
}

void EditorUi::DrawStatus(const CloudSession::View& v)
{
    ImGui::Separator();
    if (v.installing)
    {
        const auto& p = v.progress;
        const float frac = p.totalBytes > 0 ? float(double(p.finishedBytes) / double(p.totalBytes)) : 0.0f;
        const float cancelW = ImGui::CalcTextSize("Cancel").x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::ProgressBar(p.totalBytes > 0 ? frac : -1.0f * float(ImGui::GetTime()),
                           ImVec2(ImGui::GetContentRegionAvail().x - cancelW - ImGui::GetStyle().ItemSpacing.x, 0), v.installMessage.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Cancel##install")) m_plugin.Cloud().CancelInstall();
        return;
    }
    ImGui::AlignTextToFramePadding();
    if (v.installFailed && !v.installMessage.empty())
    {
        ImGui::TextColored(ColV(Th().error), "%s", v.installMessage.c_str());
        if (v.installNeedsSignIn && v.account != CloudSession::Account::SignedIn)
        {
            ImGui::SameLine();
            if (v.account == CloudSession::Account::SigningIn)
                ImGui::TextDisabled("Confirm the code above on sample.cloud; the preset follows.");
            else if (AccentButton("Sign in##status"))
                m_plugin.Cloud().SignIn();
        }
        else if (v.installRetryable)
        {
            ImGui::SameLine();
            if (RetryButton("install", m_installRetry)) m_plugin.Cloud().RetryInstall();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("OK##clear")) m_plugin.Cloud().ClearInstallMessage();
        return;
    }
    if (!v.marksError.empty())
    {
        ImGui::TextColored(ColV(Th().error), "%s", v.marksError.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("OK##marks")) m_plugin.Cloud().ClearMarksError();
        return;
    }
    if (!m_plugin.StatusText().empty())
        ImGui::TextColored(ColV(m_plugin.StatusIsError() ? Th().error : Th().textDim), "%s", m_plugin.StatusText().c_str());
    else if (v.total >= 0)
        ImGui::TextDisabled("%lld presets", static_cast<long long>(v.total));
    const auto snap = PluginRegistry::Instance().Read();
    if (snap.scanning)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("  Scanning plugins %d/%d", snap.done, snap.total);
    }
    if (v.account == CloudSession::Account::SignedIn && !v.userName.empty())
    {
        const std::string who = "Signed in as " + v.userName;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - ImGui::CalcTextSize(who.c_str()).x - ImGui::GetStyle().WindowPadding.x));
        ImGui::TextDisabled("%s", who.c_str());
    }
}

void EditorUi::DrawTerms(const CloudSession::View& v)
{
    if (v.termsNeeded && !ImGui::IsPopupOpen("Terms of the preset")) ImGui::OpenPopup("Terms of the preset");
    ImGui::SetNextWindowSize(ImVec2(440.0f * m_scale, 0));
    if (!ImGui::BeginPopupModal("Terms of the preset", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextWrapped("%s comes with terms you need to accept once before you can use it.", v.termsTitle.c_str());
    if (!v.termsUrl.empty() && ImGui::Button("Read the terms")) Later([url = v.termsUrl] { platform::OpenUrl(url.c_str()); });
    ImGui::Spacing();
    if (AccentButton("Accept"))
    {
        m_plugin.Cloud().AcceptTerms();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Decline") || !v.termsNeeded)
    {
        if (v.termsNeeded) m_plugin.Cloud().DeclineTerms();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

bool EditorUi::CanTag(const CloudSession::View& v) const
{
    // signed out, the button signs in; a server without own tags has no button
    return v.ownTagsKnown || v.account == CloudSession::Account::SignedOut;
}

void EditorUi::AskTags(const CloudSession::View& v, const std::string& assetId, const std::string& title)
{
    if (v.account != CloudSession::Account::SignedIn)
    {
        m_plugin.Cloud().SignIn();
        return;
    }
    m_tagAsk = TagAsk{assetId, title};
    m_newTag[0] = 0;
}

void EditorUi::DrawOwnTags(const CloudSession::View& v)
{
    static const char* const kPopup = "Your tags";
    const bool opening = m_tagAsk && !ImGui::IsPopupOpen(kPopup);
    if (opening)
    {
        m_plugin.Cloud().ClearMarksError();
        m_plugin.Cloud().LoadAllTags();
        ImGui::OpenPopup(kPopup);
    }
    ImGui::SetNextWindowSize(ImVec2(440.0f * m_scale, 0));
    if (!ImGui::BeginPopupModal(kPopup, nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (!m_tagAsk || !v.ownTagsKnown) // signed out meanwhile
    {
        m_tagAsk.reset();
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const std::string id = m_tagAsk->id;
    std::vector<std::string> pub, own;
    for (const auto& a : v.results)
        if (a.id == id) pub = a.tags;
    if (const auto it = v.ownTags.find(id); it != v.ownTags.end()) own = it->second;
    auto& cloud = m_plugin.Cloud();

    ImGui::TextWrapped("%s", m_tagAsk->title.c_str());
    if (!pub.empty())
    {
        std::string list;
        for (const auto& t : pub) list += (list.empty() ? "Everyone sees: " : ", ") + t;
        ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().textDim));
        ImGui::TextWrapped("%s", list.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();
    bool first = true;
    const float maxW = ImGui::GetContentRegionAvail().x;
    const auto chip = [&](const std::string& key, const std::string& text, bool cross, bool outlined, const char* tip) {
        const std::string shown = Ellipsize(text, maxW - ChipWidth(std::string(), cross));
        ChipFlow(first, ChipWidth(shown, cross));
        first = false;
        const bool clicked = Chip(key.c_str(), shown, cross, false, false, outlined);
        if (TipHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("%s", tip);
        return clicked;
    };
    for (const auto& t : own)
        if (chip("##own-" + t, t, true, true, "Click to take this tag off")) cloud.ChangeOwnTags(id, {}, {t});
    const float chipH = ImGui::GetTextLineHeight() + ImGui::GetStyle().FramePadding.y;
    if (own.empty())
    {
        // as high as a line of chips: the first tag does not move what is under it
        const float y = ImGui::GetCursorPosY();
        ImGui::TextDisabled("No tags of your own on it yet.");
        ImGui::SetCursorPosY(y + chipH + ImGui::GetStyle().ItemSpacing.y);
    }
    ImGui::Spacing();

    const float addW = ImGui::CalcTextSize("Add").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    if (opening) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(maxW - addW - ImGui::GetStyle().ItemSpacing.x);
    bool add = ImGui::InputTextWithHint("##newtag", "Add a tag: warm, dark, slow attack", m_newTag, sizeof m_newTag, ImGuiInputTextFlags_EnterReturnsTrue);
    if (add) ImGui::SetKeyboardFocusHere(-1); // the next one can be typed at once
    const std::string typed = CloudSession::CleanTag(m_newTag);
    ImGui::SameLine();
    const bool there = HasTag(pub, typed) || HasTag(own, typed);
    ImGui::BeginDisabled(typed.empty() || there);
    add |= ImGui::Button("Add");
    ImGui::EndDisabled();
    if (add && !typed.empty())
    {
        if (!there) cloud.ChangeOwnTags(id, {typed}, {});
        m_newTag[0] = 0;
    }
    // Every tag in use, so that nobody makes up another word for one of them: the user's recent
    // ones first, then the most common ones.
    std::map<std::string, int64_t> counts = v.allTags.empty() ? v.tagCounts : v.allTags;
    for (const auto& [asset, tags] : v.ownTags)
        for (const auto& t : tags) counts.emplace(t, 0);
    const auto known = CloudSession::SuggestTags(v.recentTags, counts, pub, own, typed, 1000);
    ImGui::Spacing();
    ImGui::PushFont(m_fontLabel);
    if (typed.empty())
        ImGui::TextDisabled("EXISTING TAGS");
    else if (there)
        ImGui::TextDisabled("THIS PRESET HAS \"%s\" ALREADY", typed.c_str());
    else if (counts.count(typed))
        ImGui::TextDisabled("EXISTING TAGS WITH \"%s\"", typed.c_str());
    else
        ImGui::TextDisabled(known.empty() ? "\"%s\" IS NOT AMONG THE COMMON TAGS" : "\"%s\" IS NOT AMONG THE COMMON TAGS. LIKE IT:", typed.c_str());
    ImGui::PopFont();
    // always as high: the dialog keeps its size while one types
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ImGui::GetStyle().ItemSpacing.x, ImGui::GetStyle().ItemSpacing.y));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ColV(Th().bg));
    ImGui::BeginChild("##known", ImVec2(0, chipH * 6.0f + ImGui::GetStyle().ItemSpacing.y * 7.0f), ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (m_tagsTyped != typed)
    {
        m_tagsTyped = typed;
        ImGui::SetScrollY(0.0f);
    }
    first = true;
    for (const auto& t : known)
    {
        const auto n = counts.find(t);
        const int64_t presets = n != counts.end() ? n->second : 0;
        const std::string tip = presets > 0 ? "On " + std::to_string(presets) + (presets == 1 ? " preset" : " presets") + ". Click to add it here too." : "One of your own tags. Click to add it here too.";
        if (chip("##known-" + t, t, false, false, tip.c_str()))
        {
            cloud.ChangeOwnTags(id, {t}, {});
            m_newTag[0] = 0;
        }
    }
    ImGui::EndChild();
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ColV(v.marksError.empty() ? Th().textDim : Th().error));
    ImGui::TextWrapped("%s", v.marksError.empty() ? "Only you see your tags. If many people add the same one, it may become public." : v.marksError.c_str());
    ImGui::PopStyleColor();
    ImGui::Spacing();
    if (ImGui::Button("Done", ImVec2(maxW, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        m_tagAsk.reset();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void EditorUi::DrawDeletePreset(const CloudSession::View& v)
{
    static const char* const kPopup = "Delete preset";
    if (m_deleteAsk && !ImGui::IsPopupOpen(kPopup))
    {
        m_plugin.Cloud().ClearDeleteError();
        ImGui::OpenPopup(kPopup);
    }
    ImGui::SetNextWindowSize(ImVec2(440.0f * m_scale, 0));
    if (!ImGui::BeginPopupModal(kPopup, nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (!m_deleteAsk || v.deleted != m_deleteAsk->deletedBefore)
    {
        m_deleteAsk.reset();
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const bool busy = !v.deletingId.empty();
    const std::string synth = m_deleteAsk->synth.empty() ? std::string() : " (" + m_deleteAsk->synth + ")";
    ImGui::TextWrapped("Delete \"%s\"%s from sample.cloud?", m_deleteAsk->title.c_str(), synth.c_str());
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().textDim));
    ImGui::TextWrapped("%s", m_deleteAsk->isPublic ? "It leaves the catalog and your profile for everyone. You cannot undo this. Projects that use the sound keep it."
                                                   : "You cannot undo this. Projects that use the sound keep it.");
    ImGui::PopStyleColor();
    if (!v.deleteError.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().error));
        ImGui::TextWrapped("Not deleted: %s", v.deleteError.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(busy ? "Deleting...###delete" : v.deleteError.empty() ? "Delete###delete" : "Try again###delete"))
        m_plugin.Cloud().DeletePreset(m_deleteAsk->id);
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
    {
        m_deleteAsk.reset();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SetItemDefaultFocus();
    ImGui::EndDisabled();
    ImGui::EndPopup();
}

// =====================================================================================
// Upload
// =====================================================================================

void EditorUi::OpenUpload(bool fresh)
{
    m_page = Page::Upload;
    Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
    CloudSession& cloud = m_plugin.Cloud();
    bool busy = false, done = false;
    cloud.Read([&](const CloudSession::View& v) {
        busy = v.uploading;
        done = v.uploadDone;
    });
    if (busy || m_plugin.UploadPreparing()) return; // show how it goes
    if (done) cloud.ClearUpload();
    // Back on the page for the same sound, the form stays as it was typed or filled in (an assistant's
    // fill_upload_form included); after an upload, or for another sound, it starts again.
    const auto d = m_plugin.CurrentUploadDefaults();
    const std::string key = m_plugin.UploadKey(d);
    if (!fresh && !done && !key.empty() && key == m_upload.openedFor)
    {
        m_upload.error.clear();
        cloud.LoadUploadConfig();
        return;
    }
    if (m_upload.edited && !done) m_uploadBefore = std::make_unique<UploadForm>(m_upload);
    m_upload.edited = false;
    cloud.ClearUpload(); // a failed upload of the last sound must not be retried from this form
    m_upload.openedFor = key;
    // A fresh form for the current sound; the choices of the last upload stay.
    m_upload.titleFromSynth = d.titleFromSynth;
    std::snprintf(m_upload.title, sizeof m_upload.title, "%s", d.title.c_str());
    std::snprintf(m_upload.description, sizeof m_upload.description, "%s", d.description.c_str());
    m_upload.patchAuthor = d.patchAuthor;
    m_upload.categoryHints = d.categoryHints;
    m_upload.rights = false;
    // the last upload's tags were about that sound
    m_upload.tags[0] = 0;
    m_upload.sequence.reset();
    m_upload.licenseWanted.clear();
    m_upload.error.clear();
    m_upload.updateId.clear();
    m_upload.updateGiven = m_upload.targetDecided = false; // decided once the user's presets are known
    cloud.LoadUploadConfig();
}

const MyPreset* EditorUi::UpdateCandidate(const CloudSession::View& v) const
{
    const auto* hosted = m_plugin.Hosted();
    if (!hosted || !v.mineLoaded) return nullptr;
    const auto it = v.mine.find(m_upload.updateGiven ? m_upload.updateId : m_plugin.Preset().assetId);
    if (it == v.mine.end() || !CanUpdatePreset(v.uploadConfig, it->second, host::FormatName(hosted->Desc().format))) return nullptr;
    return &it->second;
}

void EditorUi::FillFromPreset(const MyPreset& p)
{
    std::snprintf(m_upload.title, sizeof m_upload.title, "%s", p.title.c_str());
    std::snprintf(m_upload.description, sizeof m_upload.description, "%s", p.description.c_str());
    std::string tags;
    for (const auto& t : p.tags) tags += (tags.empty() ? "" : ", ") + t;
    std::snprintf(m_upload.tags, sizeof m_upload.tags, "%s", tags.c_str());
    m_upload.titleFromSynth = false;
    m_upload.sequence.reset();
    m_upload.category = -1;
    m_upload.categoryHints = {p.category};
}

void EditorUi::FillFromSynth()
{
    const auto d = m_plugin.CurrentUploadDefaults();
    std::snprintf(m_upload.title, sizeof m_upload.title, "%s", d.title.c_str());
    std::snprintf(m_upload.description, sizeof m_upload.description, "%s", d.description.c_str());
    m_upload.tags[0] = 0;
    m_upload.titleFromSynth = d.titleFromSynth;
    m_upload.sequence.reset();
    m_upload.category = -1;
    m_upload.categoryHints = d.categoryHints;
}

void EditorUi::RestoreUploadDraft()
{
    const UploadDraft draft = m_plugin.GetUploadDraft();
    if (draft.Empty()) return;
    const auto d = m_plugin.CurrentUploadDefaults();
    const std::string key = m_plugin.UploadKey(d);
    // projects from before 0.1.23 have the key without the preset's id
    if (key != draft.openedFor && key != draft.openedFor + '\n' + m_plugin.Preset().assetId) return; // another sound now: its form starts afresh
    m_upload.openedFor = key;
    std::snprintf(m_upload.title, sizeof m_upload.title, "%s", draft.title.c_str());
    std::snprintf(m_upload.description, sizeof m_upload.description, "%s", draft.description.c_str());
    std::snprintf(m_upload.tags, sizeof m_upload.tags, "%s", draft.tags.c_str());
    std::snprintf(m_upload.author, sizeof m_upload.author, "%s", draft.author.c_str());
    m_upload.authorFilled = !draft.author.empty();
    m_upload.titleFromSynth = d.titleFromSynth && draft.title == d.title;
    m_upload.patchAuthor = d.patchAuthor;
    m_upload.category = -1; // picked by name once the categories load
    m_upload.categoryHints = draft.category.empty() ? d.categoryHints : std::vector<std::string>{draft.category};
    if (draft.sequence.empty()) m_upload.sequence.reset();
    else m_upload.sequence = draft.sequence == "none" ? std::string() : draft.sequence;
    m_upload.licenseWanted = draft.license;
    m_upload.makePublic = draft.makePublic;
    m_upload.rights = false; // asked each time
    m_upload.updateId = draft.updateId;
    m_upload.updateGiven = !draft.updateId.empty() && draft.updateId != m_plugin.Preset().assetId;
    m_upload.targetDecided = true;
    m_upload.edited = draft.title != d.title || draft.description != d.description || !draft.tags.empty();
    m_upload.error.clear();
}

void EditorUi::SaveUploadDraft(const UploadConfig& c)
{
    if (m_upload.openedFor.empty() || !m_upload.targetDecided) return; // the form is not filled in yet
    UploadDraft draft;
    draft.openedFor = m_upload.openedFor;
    draft.title = m_upload.title;
    draft.description = m_upload.description;
    draft.tags = m_upload.tags;
    draft.author = m_upload.author;
    if (m_upload.category >= 0 && m_upload.category < int(c.categories.size())) draft.category = c.categories[size_t(m_upload.category)].name;
    else if (!m_upload.categoryHints.empty()) draft.category = m_upload.categoryHints.front(); // not picked yet
    if (m_upload.sequence) draft.sequence = m_upload.sequence->empty() ? "none" : *m_upload.sequence;
    if (!m_upload.licenseWanted.empty()) draft.license = m_upload.licenseWanted;
    else if (m_upload.license >= 0 && m_upload.license < int(c.licenses.size())) draft.license = c.licenses[size_t(m_upload.license)].slug;
    draft.makePublic = m_upload.makePublic;
    draft.updateId = m_upload.updateId;
    m_plugin.SetUploadDraft(draft);
}

void EditorUi::ApplyUploadFill(const UploadFormFill& fill)
{
    OpenUpload(true); // a fresh form for the current sound, then what the assistant gave over it
    if (fill.title) std::snprintf(m_upload.title, sizeof m_upload.title, "%s", fill.title->c_str());
    if (fill.description) std::snprintf(m_upload.description, sizeof m_upload.description, "%s", fill.description->c_str());
    if (fill.tags)
    {
        std::string joined;
        for (const auto& t : *fill.tags) joined += (joined.empty() ? "" : ", ") + t;
        std::snprintf(m_upload.tags, sizeof m_upload.tags, "%s", joined.c_str());
    }
    if (!fill.category.empty())
    {
        m_upload.category = -1;
        m_upload.categoryHints = {fill.category}; // picked once the categories load
    }
    if (!fill.license.empty()) m_upload.licenseWanted = fill.license;
    if (!fill.author.empty())
    {
        std::snprintf(m_upload.author, sizeof m_upload.author, "%s", fill.author.c_str());
        m_upload.authorFilled = true;
    }
    if (fill.makePublic) m_upload.makePublic = *fill.makePublic;
    m_upload.updateId = fill.updateId;
    m_upload.updateGiven = !fill.updateId.empty();
    m_upload.targetDecided = true;
    m_upload.edited = true;
}

void EditorUi::SubmitUpload(const CloudSession::View& v)
{
    const UploadConfig& c = v.uploadConfig;
    PresetUpload u;
    u.title = m_upload.title;
    while (!u.title.empty() && u.title.back() == ' ') u.title.pop_back();
    u.description = m_upload.description;
    const auto& cat = c.categories[size_t(m_upload.category)];
    u.category = cat.name;
    u.license = c.licenses[size_t(m_upload.license)].slug;
    u.makePublic = m_upload.makePublic;
    if (!m_upload.updateId.empty())
    {
        const MyPreset* p = UpdateCandidate(v);
        if (!p || p->id != m_upload.updateId) return; // the form shows what is left to choose
        u.assetId = p->id;
        u.baseRevision = p->revision;
        u.makePublic = p->IsPublic();
    }
    // tags: comma separated, trimmed, lower case, no repeats
    std::vector<std::string> typed(1);
    for (const char* p = m_upload.tags; *p; ++p)
        if (*p == ',') typed.emplace_back();
        else typed.back() += *p;
    u.tags = CleanTags(typed, c.maxTags);
    if (c.authorName.empty())
    {
        u.setAuthorName = m_upload.author;
        while (!u.setAuthorName.empty() && u.setAuthorName.back() == ' ') u.setAuthorName.pop_back();
    }
    m_upload.error.clear();
    std::string error;
    const UploadSequence* sequence = PreviewSequence(c, m_upload.updateId.empty() ? nullptr : UpdateCandidate(v));
    if (!m_plugin.StartUpload(std::move(u), RendersToMake(c, cat.phrase, cat.root, sequence), c.previewBytes, error)) m_upload.error = error;
    else m_sequenceFor[cat.name] = sequence ? sequence->id : std::string();
}

const UploadSequence* EditorUi::PreviewSequence(const UploadConfig& c, const MyPreset* update) const
{
    if (m_upload.sequence) return c.Sequence(*m_upload.sequence);
    if (update) return c.Sequence(update->previewSequence);
    if (m_upload.category < 0 || m_upload.category >= int(c.categories.size())) return nullptr;
    const auto last = m_sequenceFor.find(c.categories[size_t(m_upload.category)].name);
    return last == m_sequenceFor.end() ? nullptr : c.Sequence(last->second);
}

void EditorUi::DrawPreviewChoice(const CloudSession::View& v, const MyPreset* update)
{
    const UploadConfig& c = v.uploadConfig;
    const ImGuiStyle& st = ImGui::GetStyle();
    const bool ready = m_upload.category >= 0 && m_upload.category < int(c.categories.size());
    const UploadSequence* chosen = ready ? PreviewSequence(c, update) : nullptr;
    const std::string standard = ready ? "Standard for " + c.categories[size_t(m_upload.category)].name : std::string();
    const bool listening = m_plugin.Listening();
    auto listen = [&](const UploadSequence* sequence) {
        const auto& cat = c.categories[size_t(m_upload.category)];
        m_listenSince = std::chrono::steady_clock::now();
        m_listenError = m_plugin.Listen(RendersToMake(c, cat.phrase, cat.root, sequence).front()) ? "" : "The DAW is not running its audio.";
    };
    auto pick = [&](const UploadSequence* sequence) {
        m_upload.sequence = sequence ? sequence->id : std::string();
        m_upload.edited = true;
        if (listening) listen(sequence);
    };

    const float buttonW = ImGui::CalcTextSize("Listen").x + st.FramePadding.x * 4;
    ImGui::BeginDisabled(!ready);
    ImGui::SetNextItemWidth(std::max(60.0f * m_scale, ImGui::GetContentRegionAvail().x - buttonW - st.ItemSpacing.x));
    if (ImGui::BeginCombo("##preview", !ready ? "Choose a category first" : chosen ? chosen->name.c_str() : standard.c_str(), ImGuiComboFlags_HeightLarge))
    {
        // back from writing one on the site: it is in the list without opening the form again
        if (ImGui::IsWindowAppearing() && m_sequencesMayChange && !v.uploadConfigLoading) m_plugin.Cloud().LoadUploadConfig();
        if (ImGui::Selectable(standard.c_str(), !chosen)) pick(nullptr);
        // the user's own first, then the built-in ones under their headings, as the server has them
        std::vector<std::string> headings;
        for (const auto& s : *c.sequences)
            if (std::find(headings.begin(), headings.end(), s.category) == headings.end()) headings.push_back(s.category);
        for (const auto& heading : headings)
        {
            ImGui::Spacing();
            ImGui::PushFont(m_fontLabel);
            ImGui::TextDisabled("%s", heading.empty() ? "MY SEQUENCES" : Upper(heading).c_str());
            ImGui::PopFont();
            for (const auto& s : *c.sequences)
            {
                if (s.category != heading) continue;
                const bool fits = c.Fits(s);
                const std::string label = s.name + (fits ? "" : "  (too long for a preview)");
                ImGui::PushID(s.id.c_str());
                ImGui::BeginDisabled(!fits);
                if (ImGui::Selectable(label.c_str(), chosen && chosen->id == s.id)) pick(&s);
                ImGui::EndDisabled();
                ImGui::PopID();
            }
        }
        if (!c.sequencesUrl.empty())
        {
            ImGui::Separator();
            if (ImGui::Selectable("Write your own on sample.cloud..."))
            {
                m_sequencesMayChange = true;
                Later([url = c.sequencesUrl] { platform::OpenUrl(url.c_str()); });
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button(listening ? "Stop###listen" : "Listen###listen", ImVec2(buttonW, 0)))
    {
        if (listening) m_plugin.StopListening();
        else listen(chosen);
    }
    if (ImGui::IsItemHovered() && !listening) ImGui::SetTooltip("Plays the preview with the sound as it is now");
    ImGui::EndDisabled();
    // a DAW can leave the plugin asleep while its transport is stopped
    const bool asleep = listening && m_plugin.ListenPosition() <= 0.0 && std::chrono::steady_clock::now() - m_listenSince > std::chrono::milliseconds(1500);
    if (asleep) ImGui::TextDisabled("Waiting for the DAW: press play in it.");
    else if (!m_listenError.empty()) ImGui::TextDisabled("%s", m_listenError.c_str());
}

void EditorUi::DrawUpload(const CloudSession::View& v)
{
    if (m_devUploadDone)
    {
        m_devUploadDone = false;
        CloudSession::View dv = v;
        dv.account = CloudSession::Account::SignedIn;
        dv.uploadConfigLoaded = dv.uploadDone = dv.uploadedPublic = dv.uploadedPreview = true;
        dv.uploading = dv.uploadNeedsSignIn = false;
        dv.uploadError.clear();
        dv.uploadedTitle = "Night Ferry";
        dv.uploadedSynth = "Pathogen";
        dv.uploadedCategory = "Pads";
        dv.uploadedPageUrl = dv.uploadConfig.profileUrl = "https://sample.cloud";
        dv.uploadConfig.uploadsToday = 7;
        dv.uploadConfig.uploadsPerDay = 300;
        if (!m_devUploadStage.empty())
        {
            dv.uploadDone = false;
            dv.uploading = true;
            dv.uploadStage = m_devUploadStage;
            std::snprintf(m_upload.title, sizeof m_upload.title, "Night Ferry");
        }
        DrawUpload(dv);
        m_devUploadDone = true;
        return;
    }
    using A = CloudSession::Account;
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, ImGui::GetCursorPosY() + st.WindowPadding.y));
    ImGui::BeginChild("##upload", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PushTextWrapPos(std::min(ImGui::GetContentRegionAvail().x, 620.0f * m_scale));

    // the progress and done pages are centered cards that say it all; the other states keep a page title
    const bool cardPage = v.uploadConfigLoaded && m_plugin.Hosted() && (v.uploadDone || v.uploading || m_plugin.UploadPreparing());
    auto* hosted = m_plugin.Hosted();
    if (!cardPage)
    {
        ImGui::PushFont(m_fontTitle);
        ImGui::TextUnformatted("Upload to your sample.cloud profile");
        ImGui::PopFont();
        if (hosted) ImGui::TextDisabled("The current sound of %s (%s), with a preview Chameleon plays.", hosted->Desc().name.c_str(), FormatLabel(hosted->Desc().format));
        ImGui::Spacing();
    }

    // after a new sign-in, the form needs its config again
    if (v.account == A::SignedIn && !v.uploadConfigLoaded && !v.uploadConfigLoading && v.uploadConfigError.empty() && !v.uploadNeedsSignIn)
        m_plugin.Cloud().LoadUploadConfig();

    if (!hosted)
        ImGui::TextDisabled("Load a synth first.");
    else if (v.account == A::SignedOut || v.account == A::SigningIn)
        DrawAccount(v, "upload presets");
    else if (v.uploadNeedsSignIn)
    {
        ImGui::TextWrapped("Your sign-in is from before uploads existed. Sign in again and allow Chameleon to upload presets.");
        if (AccentButton("Sign in again")) m_plugin.Cloud().SignInForUploads();
    }
    else if ((v.uploadConfigLoading && !v.uploadConfigLoaded) || v.account == A::Checking)
        ImGui::TextDisabled("Loading...");
    else if (!v.uploadConfigError.empty() && !v.uploadConfigLoaded) // a failed refresh leaves the form in place
    {
        if (ErrorNotice("uploadConfig", "Could not open the upload form", v.uploadConfigError,
                        v.uploadConfigRetryable ? &m_uploadConfigRetry : nullptr))
            m_plugin.Cloud().LoadUploadConfig();
    }
    else if (v.uploadConfigLoaded)
    {
        if (m_plugin.UploadPreparing())
            DrawUploadProgress(v, true);
        else if (v.uploading)
            DrawUploadProgress(v, false);
        else if (v.uploadDone)
        {
            m_plugin.SetUploadDraft({}); // it went up: the next form starts afresh
            m_upload.edited = false;
            DrawUploadDone(v);
        }
        else
        {
            DrawUploadForm(v);
            SaveUploadDraft(v.uploadConfig);
        }

        if (!m_plugin.UploadPrepareError().empty() && !v.uploading && !v.uploadDone)
            ImGui::TextColored(ColV(Th().error), "%s", m_plugin.UploadPrepareError().c_str());
        if (!v.uploadError.empty())
        {
            ImGui::Spacing();
            if (ErrorNotice("upload", "The upload did not go through", v.uploadError, v.uploadRetryable ? &m_uploadRetry : nullptr))
                m_plugin.Cloud().RetryUpload();
            if (v.uploadNeedsSignIn && AccentButton("Sign in again")) m_plugin.Cloud().SignInForUploads();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
}

void EditorUi::DrawUploadDone(const CloudSession::View& v)
{
    // A centered card: check mark, title, what went up, where to see it; "Upload another" under it.
    // Every line is measured first, so the whole block can sit in the middle of the page.
    const float s = m_scale;
    const ImGuiStyle& st = ImGui::GetStyle();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float width = std::min(avail.x, 470.0f * s);
    const float padX = 28.0f * s, padY = 26.0f * s, iconR = 22.0f * s;
    const float inner = width - padX * 2;
    const uint32_t tone = v.uploadedPublic ? Th().ok : Th().accent;
    ImGui::PushTextWrapPos(-1.0f); // lines are wrapped here, by hand, to be centered

    auto buttonW = [&](const char* label) { return ImGui::CalcTextSize(label, nullptr, true).x + st.FramePadding.x * 2; };
    auto wrap = [&](const std::string& text) {
        std::vector<std::string> lines;
        std::string line, word;
        auto flush = [&] {
            if (word.empty()) return;
            const std::string tryLine = line.empty() ? word : line + " " + word;
            if (!line.empty() && ImGui::CalcTextSize(tryLine.c_str()).x > inner)
            {
                lines.push_back(line);
                line = word;
            }
            else
                line = tryLine;
            word.clear();
        };
        for (char ch : text)
            if (ch == ' ') flush();
            else word += ch;
        flush();
        if (!line.empty()) lines.push_back(line);
        return lines;
    };

    // the pieces and their sizes
    const char* caption = v.uploadedUpdate ? "Updated on sample.cloud" : "Uploaded to sample.cloud";
    ImGui::PushFont(m_fontTitle);
    const std::string title = Ellipsize(v.uploadedTitle.empty() ? std::string("Uploaded") : v.uploadedTitle, inner);
    const ImVec2 titleSize = ImGui::CalcTextSize(title.c_str());
    ImGui::PopFont();
    const char* pill = v.uploadedPublic ? "Public" : "Private";
    const float pillFs = ImGui::GetFontSize() * 0.85f;
    const ImVec2 pillText = ImGui::GetFont()->CalcTextSizeA(pillFs, FLT_MAX, 0.0f, pill);
    const ImVec2 pillSize(pillText.x + 16.0f * s, pillText.y + 6.0f * s);
    std::string meta = v.uploadedSynth;
    if (!v.uploadedCategory.empty()) meta += (meta.empty() ? "" : "  \xC2\xB7  ") + v.uploadedCategory;
    meta += std::string(meta.empty() ? "" : "  \xC2\xB7  ") + (v.uploadedPreview ? "with a preview" : "no preview: it made no sound");
    meta = Ellipsize(meta, inner - pillSize.x - 10.0f * s);
    const float metaW = pillSize.x + 10.0f * s + ImGui::CalcTextSize(meta.c_str()).x;
    const std::vector<std::string> message = wrap(v.uploadedPublic && v.uploadedUpdate ? "Everyone who gets it from now on gets this sound."
                                                    : v.uploadedPublic ? "Published: it is in the sample.cloud catalog and on your profile."
                                                                   : "Only you see it. Publish it on sample.cloud when it is ready.");
    const char* openLabel = "Open on sample.cloud";
    const bool hasOpen = !v.uploadedPageUrl.empty();
    const std::string& listUrl = v.uploadedPublic ? v.uploadConfig.profileUrl : v.uploadConfig.accountUrl;
    const char* listLabel = v.uploadedPublic ? "Your profile" : "Your presets";
    const bool hasList = !listUrl.empty();
    const float gapBtn = 8.0f * s;
    const float buttonsW = (hasOpen ? buttonW(openLabel) : 0) + (hasList ? buttonW(listLabel) : 0) + (hasOpen && hasList ? gapBtn : 0);
    const float lineH = ImGui::GetTextLineHeight(), frameH = ImGui::GetFrameHeight();

    const float cardH = padY + iconR * 2 + 14.0f * s + lineH + 2.0f * s + titleSize.y + 10.0f * s + std::max(pillSize.y, lineH) + 16.0f * s +
                        lineH * message.size() + ((hasOpen || hasList) ? 20.0f * s + frameH : 0) + padY;
    const float belowH = 18.0f * s + frameH;
    const UploadConfig& cfg = v.uploadConfig;
    const bool hasQuota = cfg.uploadsPerDay > 0;
    const float totalH = cardH + belowH + (hasQuota ? 6.0f * s + lineH : 0);

    const float x0 = origin.x + std::max(0.0f, (avail.x - width) * 0.5f);
    const float y0 = UploadCardTop(origin.y, avail.y, s);
    const float cx = x0 + width * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // the card and its check mark
    const ImVec2 p0(x0, y0), p1(x0 + width, y0 + cardH);
    const float r = 10.0f * s;
    dl->AddRectFilled(p0, p1, Col(Th().panel), r);
    dl->AddRectFilled(p0, p1, Col(tone, 0.06f), r);
    dl->AddRect(p0, p1, Col(tone, 0.30f), r);
    float y = y0 + padY;
    const ImVec2 c(cx, y + iconR);
    dl->AddCircleFilled(c, iconR, Col(tone, 0.18f), 40);
    dl->AddCircle(c, iconR, Col(tone, 0.55f), 40, 1.5f * s);
    const ImVec2 check[3] = {ImVec2(c.x - iconR * 0.40f, c.y + iconR * 0.02f), ImVec2(c.x - iconR * 0.10f, c.y + iconR * 0.32f),
                             ImVec2(c.x + iconR * 0.42f, c.y - iconR * 0.30f)};
    dl->AddPolyline(check, 3, Col(tone), ImDrawFlags_None, 2.4f * s);
    y += iconR * 2 + 14.0f * s;

    // what happened, the title, whether others see it and what went up
    ImGui::SetCursorScreenPos(ImVec2(cx - ImGui::CalcTextSize(caption).x * 0.5f, y));
    ImGui::TextDisabled("%s", caption);
    y += lineH + 2.0f * s;
    ImGui::PushFont(m_fontTitle);
    ImGui::SetCursorScreenPos(ImVec2(cx - titleSize.x * 0.5f, y));
    ImGui::TextUnformatted(title.c_str());
    ImGui::PopFont();
    y += titleSize.y + 10.0f * s;
    {
        const float rowH = std::max(pillSize.y, lineH);
        const ImVec2 a(cx - metaW * 0.5f, y + (rowH - pillSize.y) * 0.5f);
        const ImVec2 b(a.x + pillSize.x, a.y + pillSize.y);
        dl->AddRectFilled(a, b, Col(tone, 0.16f), pillSize.y * 0.5f);
        dl->AddRect(a, b, Col(tone, 0.45f), pillSize.y * 0.5f);
        dl->AddText(ImGui::GetFont(), pillFs, ImVec2(a.x + 8.0f * s, a.y + 3.0f * s), Col(v.uploadedPublic ? Th().ok : Th().accentText), pill);
        ImGui::SetCursorScreenPos(ImVec2(b.x + 10.0f * s, y + (rowH - lineH) * 0.5f));
        ImGui::TextDisabled("%s", meta.c_str());
        y += rowH + 16.0f * s;
    }
    for (const std::string& line : message)
    {
        ImGui::SetCursorScreenPos(ImVec2(cx - ImGui::CalcTextSize(line.c_str()).x * 0.5f, y));
        ImGui::TextUnformatted(line.c_str());
        y += lineH;
    }

    // where to see it
    if (hasOpen || hasList)
    {
        y += 20.0f * s;
        ImGui::SetCursorScreenPos(ImVec2(cx - buttonsW * 0.5f, y));
        if (hasOpen)
        {
            if (AccentButton(openLabel)) Later([url = v.uploadedPageUrl] { platform::OpenUrl(url.c_str()); });
            if (hasList) ImGui::SameLine(0, gapBtn);
        }
        if (hasList && ImGui::Button(listLabel)) Later([url = listUrl] { platform::OpenUrl(url.c_str()); });
    }

    // the next one, and how many are left today
    y = p1.y + 18.0f * s;
    const char* againLabel = "Upload another";
    ImGui::SetCursorScreenPos(ImVec2(cx - buttonW(againLabel) * 0.5f, y));
    if (ImGui::Button(againLabel)) OpenUpload();
    if (hasQuota)
    {
        char quota[96];
        std::snprintf(quota, sizeof quota, "%lld of %lld uploads today", static_cast<long long>(cfg.uploadsToday),
                      static_cast<long long>(cfg.uploadsPerDay));
        y += frameH + 6.0f * s;
        ImGui::SetCursorScreenPos(ImVec2(cx - ImGui::CalcTextSize(quota).x * 0.5f, y));
        ImGui::TextDisabled("%s", quota);
    }
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(ImVec2(origin.x, y0 + totalH));
    ImGui::Dummy(ImVec2(0, 0));
}

void EditorUi::DrawUploadProgress(const CloudSession::View& v, bool preparing)
{
    // A centered card while the preview renders and the upload runs: a spinner, the sound's title,
    // what is happening now and the four steps with the current one lit.
    const float s = m_scale;
    const ImGuiStyle& st = ImGui::GetStyle();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float width = std::min(avail.x, 470.0f * s);
    const float padX = 28.0f * s, padY = 26.0f * s, spinR = 22.0f * s; // the done card's check mark: the lines below stay put
    const uint32_t tone = Th().accent;
    ImGui::PushTextWrapPos(-1.0f);

    static const char* const kSteps[] = {"Preview", "Upload", "Check", "Publish"};
    int step = 0;
    if (!preparing)
    {
        const std::string& sg = v.uploadStage;
        step = sg.rfind("Checking", 0) == 0 ? 2 : sg.rfind("sample.cloud is making", 0) == 0 ? 3 : 1;
    }
    const std::string stage = preparing ? std::string("Rendering the preview...") : (v.uploadStage.empty() ? std::string("Uploading...") : v.uploadStage);
    const char* caption = (preparing ? m_plugin.UploadPreparingUpdate() : v.uploadIsUpdate) ? "Updating on sample.cloud" : "Uploading to sample.cloud";
    ImGui::PushFont(m_fontTitle);
    const std::string title = Ellipsize(m_upload.title[0] ? std::string(m_upload.title) : std::string("Your sound"), width - padX * 2);
    const ImVec2 titleSize = ImGui::CalcTextSize(title.c_str());
    ImGui::PopFont();
    const float lineH = ImGui::GetTextLineHeight(), frameH = ImGui::GetFrameHeight();
    const float smallFs = ImGui::GetFontSize() * 0.85f;
    const float trackH = 10.0f * s + 8.0f * s + smallFs;
    const float cardH = padY + spinR * 2 + 14.0f * s + lineH + 2.0f * s + titleSize.y + 12.0f * s + lineH + 22.0f * s + trackH + padY;
    const char* cancelLabel = "Cancel##preview";
    const float totalH = cardH + (preparing ? 18.0f * s + frameH : 0);

    const float x0 = origin.x + std::max(0.0f, (avail.x - width) * 0.5f);
    const float y0 = UploadCardTop(origin.y, avail.y, s);
    const float cx = x0 + width * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const ImVec2 p0(x0, y0), p1(x0 + width, y0 + cardH);
    const float r = 10.0f * s;
    dl->AddRectFilled(p0, p1, Col(Th().panel), r);
    dl->AddRectFilled(p0, p1, Col(tone, 0.05f), r);
    dl->AddRect(p0, p1, Col(tone, 0.25f), r);

    // the spinner: a faint ring and a turning arc
    float y = y0 + padY;
    const ImVec2 c(cx, y + spinR);
    dl->AddCircle(c, spinR, Col(tone, 0.18f), 48, 3.0f * s);
    const float a0 = float(ImGui::GetTime()) * 4.2f;
    dl->PathArcTo(c, spinR, a0, a0 + 1.9f, 32);
    dl->PathStroke(Col(tone), ImDrawFlags_None, 3.0f * s);
    y += spinR * 2 + 14.0f * s;

    ImGui::SetCursorScreenPos(ImVec2(cx - ImGui::CalcTextSize(caption).x * 0.5f, y));
    ImGui::TextDisabled("%s", caption);
    y += lineH + 2.0f * s;
    ImGui::PushFont(m_fontTitle);
    ImGui::SetCursorScreenPos(ImVec2(cx - titleSize.x * 0.5f, y));
    ImGui::TextUnformatted(title.c_str());
    ImGui::PopFont();
    y += titleSize.y + 12.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(cx - ImGui::CalcTextSize(stage.c_str()).x * 0.5f, y));
    ImGui::TextUnformatted(stage.c_str());
    y += lineH + 22.0f * s;

    // the steps: dots on a line, the done ones filled, the current one ringed, names under them
    {
        const int n = 4;
        const float trackW = std::min(width - padX * 2, 340.0f * s);
        const float tx0 = cx - trackW * 0.5f, gap = trackW / (n - 1), dotR = 5.0f * s;
        const float dy = y + dotR;
        for (int i = 0; i + 1 < n; ++i)
            dl->AddLine(ImVec2(tx0 + gap * i + dotR + 3.0f * s, dy), ImVec2(tx0 + gap * (i + 1) - dotR - 3.0f * s, dy),
                        Col(tone, i < step ? 0.65f : 0.18f), 2.0f * s);
        for (int i = 0; i < n; ++i)
        {
            const ImVec2 d(tx0 + gap * i, dy);
            if (i < step)
                dl->AddCircleFilled(d, dotR, Col(tone), 20);
            else if (i == step)
            {
                const float pulse = 0.5f + 0.5f * std::sin(float(ImGui::GetTime()) * 4.0f);
                dl->AddCircleFilled(d, dotR + 3.0f * s, Col(tone, 0.12f + 0.12f * pulse), 20);
                dl->AddCircleFilled(d, dotR, Col(tone), 20);
            }
            else
                dl->AddCircle(d, dotR, Col(tone, 0.35f), 20, 1.5f * s);
            const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(smallFs, FLT_MAX, 0.0f, kSteps[i]);
            dl->AddText(ImGui::GetFont(), smallFs, ImVec2(d.x - ts.x * 0.5f, dy + dotR + 8.0f * s),
                        i == step ? Col(Th().text) : ImGui::GetColorU32(ImGuiCol_TextDisabled), kSteps[i]);
        }
    }

    if (preparing)
    {
        const float cw = ImGui::CalcTextSize(cancelLabel, nullptr, true).x + st.FramePadding.x * 2;
        ImGui::SetCursorScreenPos(ImVec2(cx - cw * 0.5f, p1.y + 18.0f * s));
        if (ImGui::Button(cancelLabel)) m_plugin.CancelUpload();
    }
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos(ImVec2(origin.x, y0 + totalH));
    ImGui::Dummy(ImVec2(0, 0));
}

void EditorUi::DrawUploadTarget(const CloudSession::View& v)
{
    if (m_upload.updateGiven && !UpdateCandidate(v) && !v.uploadConfigLoading) m_upload.updateGiven = false; // gone, or not for this synth
    const MyPreset* p = UpdateCandidate(v);
    if (!v.uploadConfigLoading && !m_upload.targetDecided)
    {
        // The sound is a preset of the user's, edited: updating it is what they came for. Unless the synth
        // names another patch by now, picked in its own browser.
        m_upload.targetDecided = true;
        const auto d = m_plugin.CurrentUploadDefaults();
        const bool same = p && (!d.titleFromSynth || Lower(d.title) == Lower(p->title) || Lower(d.title) == Lower(m_plugin.Preset().title));
        if (same)
        {
            m_upload.updateId = p->id;
            if (!m_upload.edited) FillFromPreset(*p);
        }
    }
    if (!v.uploadConfigLoading && !m_upload.updateId.empty() && (!p || p->id != m_upload.updateId)) m_upload.updateId.clear(); // deleted, or another preset is loaded now
    if (!p || !m_upload.targetDecided) return;

    const bool update = !m_upload.updateId.empty();
    const std::string label = "Update \"" + Ellipsize(p->title, ImGui::GetContentRegionAvail().x * 0.6f) + "\"###target_update";
    if (ImGui::RadioButton(label.c_str(), update) && !update)
    {
        m_upload.updateId = p->id;
        if (!m_upload.edited) FillFromPreset(*p);
    }
    ImGui::SameLine(0.0f, 20.0f * m_scale);
    if (ImGui::RadioButton("Upload as new", !update) && update)
    {
        m_upload.updateId.clear();
        m_upload.rights = false;
        if (!m_upload.edited) FillFromSynth();
    }
    ImGui::PushTextWrapPos(0.0f);
    if (!m_upload.updateId.empty())
    {
        const int loaded = m_plugin.Preset().assetId == p->id ? m_plugin.Preset().revision : 0;
        if (loaded > 0 && loaded < p->revision)
            ImGui::TextColored(ColV(Th().accentText), "It was changed on sample.cloud since you loaded it (version %d there, %d here). Updating replaces that version.",
                               p->revision, loaded);
        ImGui::TextDisabled(p->IsPublic() ? "Its page, likes and packs stay. It is public: everyone who gets it from now on gets this sound."
                                          : "Its page stays. Projects that use the old sound keep it.");
    }
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
}

void EditorUi::DrawUploadForm(const CloudSession::View& v)
{
    const UploadConfig& c = v.uploadConfig;
    if (!c.emailVerified)
    {
        ImGui::TextWrapped("Confirm your email address on sample.cloud first: uploads need it.");
        if (ImGui::Button("Open your account")) Later([url = c.accountUrl] { platform::OpenUrl(url.c_str()); });
        return;
    }
    if (!m_upload.licenseWanted.empty())
    {
        for (int i = 0; i < int(c.licenses.size()); ++i)
            if (c.licenses[size_t(i)].slug == m_upload.licenseWanted) m_upload.license = i;
        m_upload.licenseWanted.clear();
    }
    if (m_upload.license >= int(c.licenses.size())) m_upload.license = 0;
    if (m_upload.category >= int(c.categories.size())) m_upload.category = -1;
    if (!m_upload.authorFilled && c.authorName.empty())
    {
        std::snprintf(m_upload.author, sizeof m_upload.author, "%s", c.accountName.c_str());
        m_upload.authorFilled = true;
    }
    if (!m_upload.categoryHints.empty() && !c.categories.empty())
    {
        // the synth's word against ours: "Bass" / "Basses", "Lead" / "Leads"
        if (const int found = CategoryFromHints(c, m_upload.categoryHints); found >= 0) m_upload.category = found;
        m_upload.categoryHints.clear();
    }

    const ImGuiStyle& st = ImGui::GetStyle();
    auto label = [&](const char* text, const char* hint = nullptr) {
        ImGui::Spacing();
        ImGui::PushFont(m_fontLabel);
        ImGui::TextDisabled("%s", text);
        if (hint)
        {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().textDim));
            ImGui::TextUnformatted(hint);
            ImGui::PopStyleColor();
        }
        ImGui::PopFont();
    };
    auto beginCard = [&](const char* id, const char* heading, float width) {
        // panel under the cards, so that the fields (panel2) stand out
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ColV(Th().panel));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f * m_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * m_scale, 12.0f * m_scale));
        ImGui::BeginChild(id, ImVec2(width, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::TextUnformatted(heading);
        ImGui::Separator();
        ImGui::PushTextWrapPos(0.0f);
    };
    auto endCard = [&] {
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    };

    // the cards scroll; the footer with the Upload button stays in view
    // (and under it, when there is one, why the last upload did not go through)
    const float footerH = ImGui::GetFrameHeight() + ImGui::GetTextLineHeightWithSpacing() + st.ItemSpacing.y * 3 + 1.0f +
                          (v.uploadError.empty() ? 0.0f : ImGui::GetTextLineHeightWithSpacing() * 4.0f + ImGui::GetFrameHeight());
    ImGui::BeginChild("##uploadBody", ImVec2(0, std::max(ImGui::GetFrameHeight() * 4.0f, ImGui::GetContentRegionAvail().y - footerH)), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float gap = 12.0f * m_scale;
    const bool twoColumns = avail >= 680.0f * m_scale;
    const float leftW = twoColumns ? std::floor((avail - gap) * 0.56f) : avail;
    const float rightW = twoColumns ? avail - gap - leftW : avail;

    if (m_uploadBefore)
    {
        // the form started again (another sound or patch name) over something not uploaded
        const std::string name = m_uploadBefore->title[0] ? m_uploadBefore->title : "untitled";
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", Ellipsize("Not uploaded yet: " + name, avail * 0.5f).c_str());
        ImGui::SameLine();
        if (ImGui::Button("Bring back what I typed"))
        {
            UploadForm back = *m_uploadBefore;
            back.openedFor = m_upload.openedFor; // it is about the sound loaded now
            back.titleFromSynth = false;
            back.patchAuthor = m_upload.patchAuthor;
            back.rights = false;
            back.updateId = m_upload.updateId; // the choice above the form stays with this sound
            back.updateGiven = m_upload.updateGiven;
            back.targetDecided = m_upload.targetDecided;
            back.error.clear();
            m_upload = std::move(back);
            m_uploadBefore.reset();
        }
        ImGui::SameLine();
        if (ImGui::Button("Dismiss##before")) m_uploadBefore.reset();
        ImGui::Spacing();
    }

    DrawUploadTarget(v);
    const MyPreset* update = m_upload.updateId.empty() ? nullptr : UpdateCandidate(v);

    beginCard("##sound", "The sound", leftW);
    label("TITLE", m_upload.titleFromSynth ? "the patch name in the synth" : nullptr);
    ImGui::SetNextItemWidth(-FLT_MIN);
    m_upload.edited |= ImGui::InputTextWithHint("##title", "What it is called", m_upload.title,
                             size_t(std::min<int64_t>(int64_t(sizeof m_upload.title), c.titleChars + 1)));
    label("CATEGORY");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##category", m_upload.category < 0 ? "Choose..." : c.categories[size_t(m_upload.category)].name.c_str()))
    {
        for (int i = 0; i < int(c.categories.size()); ++i)
            if (ImGui::Selectable(c.categories[size_t(i)].name.c_str(), i == m_upload.category) && i != m_upload.category)
            {
                m_upload.category = i, m_upload.edited = true;
                m_upload.sequence.reset(); // picked for the category before
                m_plugin.StopListening();
            }
        ImGui::EndCombo();
    }
    label("PREVIEW", "what it plays");
    DrawPreviewChoice(v, update);
    label("TAGS", "comma separated");
    ImGui::SetNextItemWidth(-FLT_MIN);
    m_upload.edited |= ImGui::InputTextWithHint("##tags", "warm, analog, evolving", m_upload.tags, sizeof m_upload.tags);
    label("DESCRIPTION", "optional");
    m_upload.edited |= WrappedTextField("##description", m_upload.description, size_t(std::min<int64_t>(int64_t(sizeof m_upload.description), c.descriptionChars + 1)),
                     ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 4.0f + st.FramePadding.y * 2), m_descriptionWrap);
    endCard();

    if (twoColumns) ImGui::SameLine(0.0f, gap);
    else ImGui::Dummy(ImVec2(0, gap * 0.5f));

    beginCard("##sharing", "Credit and sharing", rightW);
    label("AUTHOR", c.authorName.empty() ? "saved to your account" : nullptr);
    if (c.authorName.empty())
    {
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputText("##author", m_upload.author, sizeof m_upload.author);
    }
    else
    {
        char shown[96];
        std::snprintf(shown, sizeof shown, "%s", c.authorName.c_str());
        // the account page's profile section: where the credit is changed
        const std::string account = c.accountUrl.substr(0, c.accountUrl.find('#')) + "#public-profile";
        const float changeW = ImGui::CalcTextSize("Change").x + st.FramePadding.x * 2;
        ImGui::SetNextItemWidth(std::max(60.0f * m_scale, ImGui::GetContentRegionAvail().x - changeW - st.ItemSpacing.x));
        ImGui::BeginDisabled();
        ImGui::InputText("##authorSet", shown, sizeof shown, ImGuiInputTextFlags_ReadOnly);
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Change")) Later([account] { platform::OpenUrl(account.c_str()); });
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Your credit name is set on your sample.cloud account page");
    }
    if (update)
    {
        // an update keeps both; they change on the site
        std::string license = update->license;
        for (const auto& l : c.licenses)
            if (l.slug == update->license) license = l.title;
        label("LICENSE");
        ImGui::TextWrapped("%s", license.c_str());
        label("SHARING");
        ImGui::TextUnformatted(update->IsPublic() ? "Public" : "Private");
        ImGui::TextDisabled("An update leaves the license and who sees it as they are.");
    }
    else
    {
        label("LICENSE");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (!c.licenses.empty() && ImGui::BeginCombo("##license", c.licenses[size_t(m_upload.license)].title.c_str()))
        {
            for (int i = 0; i < int(c.licenses.size()); ++i)
                if (ImGui::Selectable(c.licenses[size_t(i)].title.c_str(), i == m_upload.license)) m_upload.license = i;
            ImGui::EndCombo();
        }
        if (!c.licenses.empty() && !c.licenses[size_t(m_upload.license)].summary.empty())
            ImGui::TextDisabled("%s", c.licenses[size_t(m_upload.license)].summary.c_str());

        ImGui::Spacing();
        ImGui::Spacing();
        ImGui::Checkbox("Make it public now", &m_upload.makePublic);
        ImGui::TextDisabled(m_upload.makePublic ? "It goes to the catalog and your profile." : "Only you see it until you publish it.");
    }
    ImGui::Spacing();
    ImGui::Checkbox("I made this preset or may share it under this license", &m_upload.rights);
    const std::string me = c.authorName.empty() ? std::string(m_upload.author) : c.authorName;
    if (!m_upload.patchAuthor.empty() && Lower(m_upload.patchAuthor) != Lower(me))
        ImGui::TextColored(ColV(Th().accentText), "The synth names %s as the author of this patch.", m_upload.patchAuthor.c_str());
    if (c.quotaBytes > 0)
    {
        ImGui::Spacing();
        ImGui::TextDisabled("%s of %s used, %lld of %lld uploads today", FormatSize(c.usedBytes).c_str(), FormatSize(c.quotaBytes).c_str(),
                            static_cast<long long>(c.uploadsToday), static_cast<long long>(c.uploadsPerDay));
    }
    endCard();
    ImGui::EndChild();

    // footer: what is still missing, and the button
    std::string title = m_upload.title;
    while (!title.empty() && title.back() == ' ') title.pop_back();
    const bool authorOk = !c.authorName.empty() || m_upload.author[0] != 0;
    const char* missing = title.empty()           ? "give it a title"
                          : m_upload.category < 0 ? "choose a category"
                          : !authorOk             ? "fill in the author name"
                          : c.licenses.empty()    ? "wait for the licenses to load"
                          : !m_upload.rights      ? "confirm you may share it"
                                                  : nullptr;
    ImGui::Separator();
    const float buttonW = 140.0f * m_scale;
    ImGui::AlignTextToFramePadding();
    if (missing) ImGui::TextDisabled(update ? "To update, %s." : "To upload, %s.", missing);
    else ImGui::TextDisabled(update ? "Chameleon renders a new preview and replaces both." : "Chameleon renders a preview of the sound and uploads both.");
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - buttonW));
    ImGui::BeginDisabled(missing != nullptr);
    if (AccentButton(update ? "Update###submit" : "Upload###submit", ImVec2(buttonW, 0))) SubmitUpload(v);
    ImGui::EndDisabled();
    if (!m_upload.error.empty()) ImGui::TextColored(ColV(Th().error), "%s", m_upload.error.c_str());
}

// =====================================================================================
// Settings
// =====================================================================================

void EditorUi::SettingsHeading(const char* title, const char* about)
{
    ImGui::PushFont(m_fontTitle);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    if (about && *about)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().textDim));
        ImGui::TextWrapped("%s", about);
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0, 8.0f * m_scale));
}

void EditorUi::FormLabel(const char* label)
{
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(150.0f * m_scale);
}

namespace
{
/// Dim text that wraps, under a control in the right column of a settings form.
void Hint(const char* text)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

/// Space between the rows of a settings form.
void FormGap(float scale) { ImGui::Dummy(ImVec2(0, 6.0f * scale)); }

bool IsSelfEntry(const ScanEntry& e) { return !e.ok && e.error == kSelfModuleError; }

bool Contains(const std::string& haystack, const std::string& lowerNeedle) { return Lower(haystack).find(lowerNeedle) != std::string::npos; }
} // namespace

void EditorUi::DrawSettings(const CloudSession::View& v)
{
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, ImGui::GetCursorPosY() + st.WindowPadding.y));
    const float bodyH = std::max(60.0f, ImGui::GetContentRegionAvail().y - st.WindowPadding.y);
    const float sideW = std::min(200.0f * m_scale, ImGui::GetContentRegionAvail().x * 0.3f);
    Settings s = GetSettings();
    bool changed = false;
    bool mcpChanged = false;

    // the sections
    ImGui::BeginChild("##settings-side", ImVec2(sideW, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("SETTINGS");
    ImGui::PopFont();
    int plugins = 0;
    int blocked = 0;
    {
        const auto snap = PluginRegistry::Instance().Read();
        for (const auto& e : snap.entries)
            if (e.ok)
                plugins += int(e.plugins.size());
            else if (!IsSelfEntry(e))
                ++blocked;
    }
    auto section = [&](const char* label, SettingsSection id, const std::string& count, bool warn) {
        if (ImGui::Selectable(label, m_settingsSection == id)) m_settingsSection = id;
        if (count.empty()) return;
        ImGui::SameLine(ImGui::GetWindowWidth() - st.WindowPadding.x - ImGui::CalcTextSize(count.c_str()).x);
        if (warn)
            ImGui::TextColored(ColV(Th().warn), "%s", count.c_str());
        else
            ImGui::TextDisabled("%s", count.c_str());
    };
    section("Plugins", SettingsSection::Plugins, std::to_string(plugins), false);
    section("Plugin folders", SettingsSection::Folders, blocked > 0 ? std::to_string(blocked) + " blocked" : std::string(), blocked > 0);
    section("Presets", SettingsSection::Presets, {}, false);
    section("AI assistants", SettingsSection::Ai, s.mcpEnabled ? "on" : "", false);
    section("Account", SettingsSection::Account, {}, false);
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("##settings-main", ImVec2(0, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
    switch (m_settingsSection)
    {
    case SettingsSection::Plugins: DrawSettingsPlugins(); break;
    case SettingsSection::Folders: DrawSettingsFolders(s, changed); break;
    case SettingsSection::Presets: DrawSettingsPresets(s, changed); break;
    case SettingsSection::Ai: DrawSettingsAi(s, mcpChanged); break;
    case SettingsSection::Account: DrawSettingsAccount(v); break;
    }
    if (!m_settingsError.empty()) ImGui::TextColored(ColV(Th().error), "%s", m_settingsError.c_str());
    ImGui::EndChild();

    if (changed || mcpChanged) m_settingsError = SetSettings(s) ? std::string() : "Could not save the settings to " + SettingsFilePath();
    if (mcpChanged) McpHub::Instance().ApplySettings(); // makes the token on the first enable
}

void EditorUi::DrawSettingsPlugins()
{
    const ImGuiStyle& st = ImGui::GetStyle();
    SettingsHeading("Plugins", "The CLAP and VST3 plugins Chameleon found on this computer. Synths that have presets on sample.cloud show up in Presets.");
    const auto snap = PluginRegistry::Instance().Read();

    struct Row
    {
        std::string name, format, vendor, version, status, tip;
        int kind = 0; ///< 0 presets, 1 instrument, 2 effect, 3 blocked
        host::PluginDesc desc;
    };
    std::vector<Row> rows;
    int blocked = 0;
    for (const auto& e : snap.entries)
    {
        if (IsSelfEntry(e)) continue;
        if (!e.ok)
        {
            ++blocked;
            Row r;
            r.name = fs::u8path(e.path).filename().u8string();
            r.format = FormatLabel(e.format);
            r.status = "Could not load: " + e.error;
            r.tip = e.path + "\n\nChameleon skips it. \"Retry blocked\" tries it again, for example after an update.";
            r.kind = 3;
            rows.push_back(std::move(r));
            continue;
        }
        for (const auto& d : e.plugins)
        {
            Row r;
            r.name = d.name;
            r.format = FormatLabel(d.format);
            r.vendor = d.vendor;
            r.version = d.version;
            r.tip = d.path + "\n" + d.id;
            r.desc = d;
            if (ProductOf(m_installed, d))
            {
                r.kind = 0;
                r.status = "Presets on sample.cloud";
            }
            else if (d.instrument)
            {
                r.kind = 1;
                r.status = "Instrument";
            }
            else
            {
                r.kind = 2;
                r.status = "Effect";
                r.tip += "\n\nChameleon loads instruments only.";
            }
            rows.push_back(std::move(r));
        }
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if ((a.kind == 3) != (b.kind == 3)) return b.kind == 3; // the blocked ones last
        return Lower(a.name) != Lower(b.name) ? Lower(a.name) < Lower(b.name) : a.format < b.format;
    });
    const int total = int(rows.size()) - blocked;

    // the toolbar: scan buttons and what the scan is doing on the left, the filter on the right
    ImGui::BeginDisabled(snap.scanning);
    if (ImGui::Button("Scan again")) PluginRegistry::Instance().Scan(true);
    if (blocked > 0)
    {
        ImGui::SameLine();
        if (ImGui::Button("Retry blocked")) PluginRegistry::Instance().Scan(true, true);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    if (snap.scanning)
        ImGui::TextDisabled("Scanning %d of %d: %s", std::min(snap.done + 1, std::max(snap.total, 1)), std::max(snap.total, 1),
                            fs::u8path(snap.current).filename().u8string().c_str());
    else
    {
        ImGui::TextDisabled("%d plugin%s", total, total == 1 ? "" : "s");
        if (blocked > 0)
        {
            ImGui::SameLine(0, 0);
            ImGui::TextColored(ColV(Th().warn), ", %d blocked", blocked);
        }
    }
    const float filterW = 200.0f * m_scale;
    ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - st.WindowPadding.x - filterW));
    SearchField("##plugin-filter", "Filter by name or vendor", m_pluginQuery, sizeof m_pluginQuery, filterW);

    const std::string query = Lower(m_pluginQuery);
    ImGui::Dummy(ImVec2(0, 2.0f * m_scale));
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX;
    const float tableH = std::max(ImGui::GetFrameHeight() * 3, ImGui::GetContentRegionAvail().y - (m_settingsError.empty() ? 0 : ImGui::GetFrameHeight()));
    int shown = 0;
    const auto* hosted = m_plugin.Hosted();
    if (ImGui::BeginTable("##plugins", 6, flags, ImVec2(0, tableH)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Plugin", ImGuiTableColumnFlags_WidthStretch, 2.2f);
        ImGui::TableSetupColumn("Format", ImGuiTableColumnFlags_WidthStretch, 0.6f);
        ImGui::TableSetupColumn("Vendor", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Version", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 1.7f);
        ImGui::TableSetupColumn("##load", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Loaded").x + 2 * st.FramePadding.x);
        ImGui::TableHeadersRow();
        for (const auto& r : rows)
        {
            if (!query.empty() && !Contains(r.name, query) && !Contains(r.vendor, query)) continue;
            ++shown;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(r.name.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.tip.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextDisabled("%s", r.format.c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextDisabled("%s", r.vendor.c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextDisabled("%s", r.version.c_str());
            ImGui::TableSetColumnIndex(4);
            if (r.kind == 0)
                ImGui::TextColored(ColV(Th().ok), "%s", r.status.c_str());
            else if (r.kind == 3)
                ImGui::TextColored(ColV(Th().warn), "%s", r.status.c_str());
            else
                ImGui::TextDisabled("%s", r.status.c_str());
            if (r.kind == 3 && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.tip.c_str());
            ImGui::TableSetColumnIndex(5);
            if (r.kind == 0 || r.kind == 1)
            {
                if (hosted && hosted->Desc().format == r.desc.format && hosted->Desc().id == r.desc.id)
                    ImGui::TextColored(ColV(Th().accentText), "Loaded");
                else
                {
                    ImGui::PushID(shown);
                    if (ImGui::SmallButton("Load"))
                    {
                        LoadSynth(r.desc);
                        if (r.kind == 0) m_page = Page::Browser; // its presets
                    }
                    ImGui::PopID();
                }
            }
        }
        if (shown == 0)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Dummy(ImVec2(0, 4.0f * m_scale));
            if (!rows.empty())
                ImGui::TextDisabled("No plugin matches \"%s\".", m_pluginQuery);
            else if (snap.scanning)
                ImGui::TextDisabled("Looking for plugins...");
            else
            {
                ImGui::TextUnformatted("No plugins found.");
                ImGui::TextDisabled("Install a CLAP or VST3 synth, or add the folder it is in under Plugin folders; then Scan again.");
            }
        }
        ImGui::EndTable();
    }
}

void EditorUi::DrawSettingsFolders(Settings& s, bool& changed)
{
    SettingsHeading("Plugin folders", "Chameleon looks for plugins in these folders and in the folders inside them. Add one if a synth is installed elsewhere.");
    bool rescan = false;
    const ImGuiTableFlags flags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX;
    if (ImGui::BeginTable("##folders", 3, flags))
    {
        ImGui::TableSetupColumn("Format", ImGuiTableColumnFlags_WidthFixed, 90.0f * m_scale);
        ImGui::TableSetupColumn("Folder", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, 140.0f * m_scale);
        ImGui::TableHeadersRow();
        auto row = [&](const char* format, const std::string& folder, int customIndex) {
            ImGui::PushID(format);
            ImGui::PushID(folder.c_str());
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", format);
            ImGui::TableSetColumnIndex(1);
            std::error_code ec;
            const bool exists = fs::is_directory(fs::u8path(folder), ec);
            ImGui::AlignTextToFramePadding();
            if (exists)
                ImGui::TextUnformatted(folder.c_str());
            else
            {
                ImGui::TextDisabled("%s", folder.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Not on this computer");
            }
            ImGui::TableSetColumnIndex(2);
            if (exists && ImGui::SmallButton("Open")) Later([folder] { platform::OpenFolder(folder); });
            if (customIndex >= 0)
            {
                if (exists) ImGui::SameLine();
                if (ImGui::SmallButton("Remove"))
                {
                    s.pluginFolders.erase(s.pluginFolders.begin() + customIndex);
                    changed = true;
                    rescan = true;
                }
            }
            ImGui::PopID();
            ImGui::PopID();
        };
        const std::vector<std::string> custom = s.pluginFolders;
        auto isCustom = [&](const std::string& f) { return std::find(custom.begin(), custom.end(), f) != custom.end(); };
        for (host::Format f : {host::Format::Clap, host::Format::Vst3})
            for (const auto& folder : PluginRegistry::Folders(f))
                if (!isCustom(folder)) row(FormatLabel(f), folder, -1);
        for (size_t i = 0; i < custom.size() && !rescan; ++i) row("CLAP, VST3", custom[i], int(i));
        ImGui::EndTable();
    }
    ImGui::Dummy(ImVec2(0, 4.0f * m_scale));
    if (ImGui::Button("Add a folder..."))
        Later([this] {
            if (auto picked = platform::PickFolder(m_nativeWindow, "Add a folder with CLAP or VST3 plugins", {}))
            {
                Settings st = GetSettings();
                if (std::find(st.pluginFolders.begin(), st.pluginFolders.end(), *picked) == st.pluginFolders.end()) st.pluginFolders.push_back(*picked);
                m_settingsError = SetSettings(st) ? std::string() : "Could not save the settings to " + SettingsFilePath();
                PluginRegistry::Instance().Scan(true);
            }
        });
    if (rescan) Later([] { PluginRegistry::Instance().Scan(true); }); // after the settings are saved
}

void EditorUi::DrawSettingsPresets(Settings& s, bool& changed)
{
    SettingsHeading("Presets", "How Chameleon loads synths and preset files.");

    FormLabel("Plugin format");
    ImGui::BeginGroup();
    const bool vst3 = s.preferFormat == "vst3";
    if (ImGui::RadioButton("CLAP", !vst3))
    {
        s.preferFormat = "clap";
        changed = true;
    }
    ImGui::SameLine(0, 24.0f * m_scale);
    if (ImGui::RadioButton("VST3", vst3))
    {
        s.preferFormat = "vst3";
        changed = true;
    }
    Hint("Which one to load when a synth is installed in both formats (the synth menu has the same switch). Presets apply to "
         "either, also the ones uploaded from the other format. A synth whose two builds keep different state loads the build "
         "a preset was saved from.");
    ImGui::EndGroup();
    FormGap(m_scale);

    FormLabel("Preset file");
    ImGui::BeginGroup();
    ImGui::BeginDisabled(!m_plugin.Hosted());
    if (ImGui::Button("Apply a preset file..."))
        Later([this] {
            if (auto picked = platform::PickPresetFile(m_nativeWindow, m_plugin.Preset().path))
            {
                PresetInfo p;
                p.path = *picked;
                p.title = fs::u8path(*picked).stem().u8string();
                std::string error;
                m_plugin.ApplyPreset(p, error);
            }
        });
    ImGui::EndDisabled();
    Hint(m_plugin.Hosted() ? "Loads a preset file from disk into the synth. You can also drop the file on the window."
                           : "Choose a synth first; then you can load a preset file from disk into it, or drop the file on the window.");
    Hint("Files: .fxp, .fxb, .vstpreset, .odin, .mlprog, .sxsnp, .ff2preset, .xml, .json");
    ImGui::EndGroup();
}

void EditorUi::DrawSettingsAi(Settings& s, bool& mcpChanged)
{
    SettingsHeading("AI assistants",
                    "An MCP server on this computer lets AI assistants such as Claude Code list and set the synth's parameters, play notes and "
                    "read what they sound like, keep snapshots and load another synth. Only clients that have the token can use it.");

    FormLabel("MCP server");
    if (ImGui::Checkbox("On##mcp", &s.mcpEnabled)) mcpChanged = true;
    FormGap(m_scale);

    FormLabel("Port");
    if (m_mcpPortEdit == 0) m_mcpPortEdit = s.mcpPort;
    ImGui::SetNextItemWidth(110.0f * m_scale);
    ImGui::InputInt("##mcp-port", &m_mcpPortEdit, 0, 0);
    if (ImGui::IsItemDeactivatedAfterEdit())
    {
        m_mcpPortEdit = std::clamp(m_mcpPortEdit, 1024, 65535);
        if (m_mcpPortEdit != s.mcpPort)
        {
            s.mcpPort = m_mcpPortEdit;
            mcpChanged = true;
        }
    }
    if (!s.mcpEnabled || s.mcpToken.empty()) return;
    FormGap(m_scale);

    FormLabel("Status");
    ImGui::BeginGroup();
    const auto status = mcp::Server::Instance().GetStatus();
    if (status.running)
    {
        ImGui::TextColored(ColV(Th().ok), "Running at http://127.0.0.1:%d/mcp", status.port);
        if (status.calls > 0)
            ImGui::TextDisabled("%llu calls%s%s", static_cast<unsigned long long>(status.calls), status.lastClient.empty() ? "" : ", the last from ",
                                status.lastClient.c_str());
    }
    else
        ImGui::TextColored(ColV(Th().warn), "Not running: %s", status.error.empty() ? "starting" : status.error.c_str());
    ImGui::EndGroup();
    FormGap(m_scale);

    FormLabel("Connect");
    ImGui::BeginGroup();
    const std::string url = "http://127.0.0.1:" + std::to_string(s.mcpPort) + "/mcp";
    if (ImGui::Button("Copy the Claude Code command"))
        ImGui::SetClipboardText(("claude mcp add --transport http chameleon " + url + " --header \"Authorization: Bearer " + s.mcpToken + "\"").c_str());
    ImGui::SameLine();
    // Codex (the ChatGPT desktop app, the Codex CLI and the IDE extension share ~/.codex/config.toml)
    // has no command-line flag for a fixed header, so this is the table for that file.
    if (ImGui::Button("Copy the Codex config"))
        ImGui::SetClipboardText(("[mcp_servers.chameleon]\nurl = \"" + url + "\"\nhttp_headers = { \"Authorization\" = \"Bearer " + s.mcpToken + "\" }\n").c_str());
    ImGui::SameLine();
    if (ImGui::Button("Copy the token")) ImGui::SetClipboardText(s.mcpToken.c_str());
    ImGui::SameLine();
    if (ImGui::Button("New token"))
    {
        s.mcpToken = mcp::NewToken(); // connected assistants need the new one
        mcpChanged = true;
    }
    Hint(("Claude Code: run the command in a terminal. Codex and ChatGPT: paste the config at the end of %USERPROFILE%\\.codex\\config.toml "
          "(~/.codex/config.toml on a Mac) and restart them. Other MCP clients: Streamable HTTP at " + url +
          ", header \"Authorization: Bearer <token>\". A new token cuts off the clients that have the old one.").c_str());
    ImGui::EndGroup();
}

void EditorUi::DrawSettingsAccount(const CloudSession::View& v)
{
    using A = CloudSession::Account;
    SettingsHeading("Account", "Chameleon shares its sample.cloud account with SampleCloud Player.");

    FormLabel("sample.cloud");
    ImGui::BeginGroup();
    if (v.account == A::SignedIn)
    {
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Signed in as %s", v.userName.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Sign out")) Later([this] { m_plugin.Cloud().SignOut(); });
    }
    else if (v.account == A::Checking)
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Checking...");
    }
    else
        DrawAccount(v, "get and upload presets");
    ImGui::EndGroup();
    FormGap(m_scale);

    FormLabel("Version");
    ImGui::BeginGroup();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s %s", SCC_NAME, SCC_VERSION);
    ImGui::SameLine();
    ImGui::TextDisabled("built %s", kBuildDate);
    ImGui::SameLine();
    if (ImGui::Button("Open sample.cloud")) Later([] { platform::OpenUrl("https://sample.cloud"); });
    Hint((std::string("(c) ") + SCC_YEAR + " " + SCC_VENDOR + ". Each preset's page on sample.cloud gives its author and license.").c_str());
    ImGui::EndGroup();
}

} // namespace scc
