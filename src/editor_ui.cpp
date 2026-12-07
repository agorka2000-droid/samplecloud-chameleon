#include "editor_ui.h"

#include "chameleon_plugin.h"
#include "editor_platform.h"
#include "editor_window.h"
#include "embedded_files.h"
#include "mcp/mcp_hub.h"
#include "mcp/mcp_server.h"
#include "plugin_info.h"
#include "plugin_registry.h"
#include "settings.h"
#include "theme.h"

#include <imgui.h>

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
    m.author = str(*p, "author");
    if (m.author.empty()) m.author = a.author;
    return m;
}

const char* FormatLabel(host::Format f) { return f == host::Format::Clap ? "CLAP" : "VST3"; }
} // namespace

EditorUi::EditorUi(ChameleonPlugin& plugin, void* nativeWindow) : m_plugin(plugin), m_nativeWindow(nativeWindow)
{
    UseTheme(GetSettings().theme);
    // Development aids for screenshots from the test host: a page, a theme (not saved).
    if (const char* page = std::getenv("SCC_EDITOR_PAGE"); page && std::strcmp(page, "settings") == 0) m_page = Page::Settings;
    if (const char* theme = std::getenv("SCC_EDITOR_THEME")) UseTheme(theme);
    if (const char* synth = std::getenv("SCC_EDITOR_SYNTH")) m_devProductFilter = synth; // set once the synth is matched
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
    c[ImGuiCol_ScrollbarBg] = ColV(Th().panel, 0.0f);
    c[ImGuiCol_ScrollbarGrab] = ColV(Th().border);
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
    TrackRetry(m_installRetry, v.installFailed && v.installRetryable, v.installing);
    TrackRetry(m_uploadConfigRetry, !v.uploadConfigError.empty() && v.uploadConfigRetryable, v.uploadConfigLoading);
    TrackRetry(m_uploadRetry, !v.uploadError.empty() && v.uploadRetryable, v.uploading);
    UpdateInstalled(v);
    DrawBar(v, barH);
    if (io.DisplaySize.y > barH + 4.0f) // not the Plugin view, where only the bar is ours
    {
        if (m_page == Page::Settings)
            DrawSettings();
        else if (m_page == Page::Upload)
            DrawUpload(v);
        else
            DrawBrowser(v);
    }
    DrawTerms(v);
    UpdateSearch(v);
    AutoGet(v);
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

bool EditorUi::RetryButton(const char* id, RetryWait& w)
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
    const bool clicked = ImGui::SmallButton(label) && left <= 0;
    ImGui::EndDisabled();
    if (clicked)
    {
        ++w.failures; // if this attempt fails too, the next wait is longer
        w.pending = true;
        w.since = std::chrono::steady_clock::now();
    }
    return clicked;
}

void EditorUi::UpdateInstalled(const CloudSession::View& v)
{
    const uint64_t gen = PluginRegistry::Instance().Generation();
    if (gen == m_registryGeneration && v.products.size() == m_productsSeen) return;
    m_registryGeneration = gen;
    m_productsSeen = v.products.size();
    m_installed = MatchInstalled(v.products, PluginRegistry::Instance().Plugins(false));
    if (!m_productFilter.empty() &&
        std::none_of(m_installed.begin(), m_installed.end(), [&](const InstalledProduct& p) { return p.product.slug == m_productFilter; }))
        m_productFilter.clear();
    if (!m_devProductFilter.empty() &&
        std::any_of(m_installed.begin(), m_installed.end(), [&](const InstalledProduct& p) { return p.product.slug == m_devProductFilter; }))
    {
        m_productFilter = m_devProductFilter;
        m_devProductFilter.clear();
    }
}

void EditorUi::UpdateSearch(const CloudSession::View& v)
{
    if (!v.productsLoaded || v.productsLoading) return; // the fresh list says which filter the server takes
    CloudSession::SearchFilters f;
    f.q = m_query;
    f.category = m_category;
    for (const auto& p : m_installed)
        if (m_productFilter.empty() || p.product.slug == m_productFilter) f.plugins.push_back(p.product.slug);
    if (m_searchedOnce && f == m_searched) return;
    // typing: wait until it stops for a moment
    if (m_queryDirty && std::chrono::steady_clock::now() - m_queryChanged < std::chrono::milliseconds(350)) return;
    m_queryDirty = false;
    m_searched = f;
    m_searchedOnce = true;
    m_plugin.Cloud().Search(f, false);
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

void EditorUi::DrawBar(const CloudSession::View& v, float height)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetWindowPos();
    const float w = ImGui::GetWindowWidth();
    dl->AddRectFilled(origin, ImVec2(origin.x + w, origin.y + height), Col(Th().panel));
    dl->AddLine(ImVec2(origin.x, origin.y + height - 1), ImVec2(origin.x + w, origin.y + height - 1), Col(Th().border));

    const float frameH = ImGui::GetFrameHeight();
    const float y = (height - frameH) * 0.5f;
    ImGui::SetCursorPos(ImVec2(ImGui::GetStyle().WindowPadding.x, y));

    // name
    ImGui::PushFont(m_fontTitle);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ColV(Th().accentText), "Chameleon");
    ImGui::PopFont();
    ImGui::SameLine(0, 16.0f * m_scale);

    // the hosted plugin
    std::string pluginLabel;
    if (auto* h = m_plugin.Hosted())
        pluginLabel = h->Desc().name + "  " + FormatLabel(h->Desc().format);
    else if (!m_plugin.Missing().name.empty())
        pluginLabel = "Missing: " + m_plugin.Missing().name;
    else
        pluginLabel = "Choose a synth";
    pluginLabel += "  v";
    ImGui::SetCursorPosY(y);
    if (!m_plugin.Missing().name.empty() && !m_plugin.Hosted()) ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().warn));
    else ImGui::PushStyleColor(ImGuiCol_Text, ColV(Th().text));
    if (ImGui::Button((Ellipsize(pluginLabel, 220.0f * m_scale) + "##plugin").c_str())) ImGui::OpenPopup("##pluginMenu");
    ImGui::PopStyleColor();
    if (!m_plugin.MissingReason().empty() && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s: %s", m_plugin.Missing().name.c_str(), m_plugin.MissingReason().c_str());
    DrawPluginMenu();
    ImGui::SameLine();

    // the preset: arrows and its title (or the last status)
    const float rightW = 380.0f * m_scale;
    ImGui::SetCursorPosY(y);
    bool stepPrev = ImGui::ArrowButton("##prev", ImGuiDir_Left);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Previous preset in the list");
    ImGui::SameLine(0, 2.0f * m_scale);
    bool stepNext = ImGui::ArrowButton("##next", ImGuiDir_Right);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Next preset in the list");
    if (stepPrev || stepNext) StepPreset(v, stepNext ? 1 : -1);
    ImGui::SameLine();
    {
        const float avail = std::max(40.0f, w - ImGui::GetCursorPosX() - rightW);
        std::string text = m_plugin.Preset().title;
        uint32_t color = Th().text;
        if (v.installing)
        {
            text = v.installMessage;
            color = Th().textDim;
        }
        else if (m_plugin.StatusIsError())
        {
            text = m_plugin.StatusText();
            color = Th().error;
        }
        else if (text.empty())
        {
            text = m_plugin.Hosted() ? "No preset from sample.cloud yet" : "";
            color = Th().textDim;
        }
        ImGui::SetCursorPosY(y);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ColV(color), "%s", Ellipsize(text, avail).c_str());
        if (ImGui::IsItemHovered() && !m_plugin.StatusText().empty()) ImGui::SetTooltip("%s", m_plugin.StatusText().c_str());
    }

    // right side: the view, settings
    const bool pluginView = m_plugin.CurrentView() == ChameleonPlugin::View::Plugin;
    const float bw = 70.0f * m_scale;
    const float uw = 70.0f * m_scale;
    float x = w - ImGui::GetStyle().WindowPadding.x - (bw * 2 + 4.0f * m_scale) - 84.0f * m_scale - 8.0f * m_scale - uw - 8.0f * m_scale;
    ImGui::SetCursorPos(ImVec2(x, y));
    ImGui::BeginDisabled(!m_plugin.Hosted());
    if (ToggleButton("Upload", !pluginView && m_page == Page::Upload, ImVec2(uw, 0))) OpenUpload();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(m_plugin.Hosted() ? "Upload the synth's current sound to your sample.cloud profile" : "Load a synth first");
    ImGui::SameLine(0, 8.0f * m_scale);
    if (ToggleButton("Presets", !pluginView && m_page == Page::Browser, ImVec2(bw, 0)))
    {
        m_page = Page::Browser;
        Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
    }
    ImGui::SameLine(0, 4.0f * m_scale);
    ImGui::BeginDisabled(!m_plugin.Hosted() || !m_plugin.Hosted()->HasEditor());
    if (ToggleButton("Synth", pluginView, ImVec2(bw, 0))) Later([this] { m_plugin.SetView(ChameleonPlugin::View::Plugin); });
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("The synth's own editor");
    ImGui::SameLine(0, 8.0f * m_scale);
    if (ToggleButton("Settings", !pluginView && m_page == Page::Settings, ImVec2(84.0f * m_scale, 0)))
    {
        m_page = Page::Settings;
        Later([this] { m_plugin.SetView(ChameleonPlugin::View::Browse); });
    }
    ImGui::SetCursorPos(ImVec2(0, height));
}

void EditorUi::DrawPluginMenu()
{
    if (!ImGui::BeginPopup("##pluginMenu")) return;
    const auto plugins = PluginRegistry::Instance().Plugins(true);
    if (plugins.empty()) ImGui::TextDisabled("No instruments found yet");
    // the ones sample.cloud has presets for first
    auto withPresets = [&](const host::PluginDesc& d) { return ProductOf(m_installed, d) != nullptr; };
    for (int pass = 0; pass < 2; ++pass)
    {
        bool header = false;
        for (const auto& d : plugins)
        {
            if (withPresets(d) != (pass == 0)) continue;
            if (!header)
            {
                ImGui::PushFont(m_fontLabel);
                ImGui::TextDisabled(pass == 0 ? "WITH PRESETS ON SAMPLE.CLOUD" : "OTHER INSTRUMENTS");
                ImGui::PopFont();
                header = true;
            }
            const auto* h = m_plugin.Hosted();
            const bool current = h && h->Desc().format == d.format && h->Desc().id == d.id;
            const std::string label = d.name + "  (" + FormatLabel(d.format) + (d.vendor.empty() ? "" : ", " + d.vendor) + ")##" + d.path + d.id;
            if (ImGui::Selectable(label.c_str(), current))
                Later([this, d] {
                    std::string error;
                    m_plugin.LoadHosted(d, error);
                });
        }
    }
    if (m_plugin.Hosted())
    {
        ImGui::Separator();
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
        ImGui::BeginChild("##nothing", ImVec2(0, bodyH), ImGuiChildFlags_None);
        DrawNothingInstalled(v);
        ImGui::EndChild();
    }
    else
    {
        const float sideW = std::min(220.0f * m_scale, ImGui::GetContentRegionAvail().x * 0.32f);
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

void EditorUi::DrawNothingInstalled(const CloudSession::View& v)
{
    const auto snap = PluginRegistry::Instance().Read();
    ImGui::PushFont(m_fontTitle);
    ImGui::TextUnformatted(snap.scanning && !snap.scannedOnce ? "Looking for your plugins..." : "None of your synths has presets on sample.cloud yet");
    ImGui::PopFont();
    ImGui::Spacing();
    if (snap.scanning)
        ImGui::TextDisabled("Scanning %d of %d: %s", snap.done + 1, std::max(snap.total, 1), fs::u8path(snap.current).filename().u8string().c_str());
    ImGui::TextWrapped("Chameleon shows the presets of the synths installed on this computer. sample.cloud has presets for:");
    ImGui::Spacing();
    for (const auto& p : v.products)
    {
        ImGui::Bullet();
        ImGui::SameLine();
        ImGui::TextUnformatted(p.name.c_str());
        if (!p.website.empty())
        {
            ImGui::SameLine();
            if (ImGui::SmallButton(("Get it##" + p.slug).c_str())) Later([url = p.website] { platform::OpenUrl(url.c_str()); });
        }
    }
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
    ImGui::TextWrapped("Installed one in a folder Chameleon does not look in? Add the folder in Settings.");
    if (ImGui::Button("Scan again")) PluginRegistry::Instance().Scan(true, true);
}

void EditorUi::DrawSidebar(const CloudSession::View& v, float)
{
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("SYNTHS");
    ImGui::PopFont();
    int64_t all = 0;
    for (const auto& [slug, n] : v.pluginCounts) all += n;
    char buf[256];
    std::snprintf(buf, sizeof buf, "All installed##all");
    if (ImGui::Selectable(buf, m_productFilter.empty())) m_productFilter.clear();
    if (all > 0)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("%lld", static_cast<long long>(all));
    }
    for (const auto& p : m_installed)
    {
        std::snprintf(buf, sizeof buf, "%s##p%s", p.product.name.c_str(), p.product.slug.c_str());
        if (ImGui::Selectable(buf, m_productFilter == p.product.slug)) m_productFilter = p.product.slug;
        if (ImGui::IsItemHovered())
        {
            std::string formats;
            for (const auto& d : p.plugins) formats += std::string(formats.empty() ? "" : ", ") + FormatLabel(d.format) + " " + d.version;
            ImGui::SetTooltip("%s by %s\nInstalled: %s", p.product.name.c_str(), p.product.vendor.c_str(), formats.c_str());
        }
        const auto it = v.pluginCounts.find(p.product.slug);
        if (it != v.pluginCounts.end())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%lld", static_cast<long long>(it->second));
        }
    }

    ImGui::Spacing();
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("CATEGORIES");
    ImGui::PopFont();
    if (ImGui::Selectable("Any##cat", m_category.empty())) m_category.clear();
    std::vector<std::pair<std::string, int64_t>> cats(v.categoryCounts.begin(), v.categoryCounts.end());
    std::sort(cats.begin(), cats.end(), [](const auto& a, const auto& b) { return Lower(a.first) < Lower(b.first); });
    for (const auto& [name, n] : cats)
    {
        std::snprintf(buf, sizeof buf, "%s##c%s", name.c_str(), name.c_str());
        if (ImGui::Selectable(buf, Lower(m_category) == Lower(name))) m_category = name;
        ImGui::SameLine();
        ImGui::TextDisabled("%lld", static_cast<long long>(n));
    }
    if (!m_category.empty() && v.categoryCounts.find(m_category) == v.categoryCounts.end() && !v.searching)
    {
        std::snprintf(buf, sizeof buf, "%s##csel", m_category.c_str());
        ImGui::Selectable(buf, true);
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
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##q", "Search presets", m_query, sizeof m_query))
    {
        m_queryDirty = true;
        m_queryChanged = std::chrono::steady_clock::now();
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
        ImGui::TextDisabled("No presets found");

    if (v.results.empty()) return;
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_SizingStretchProp;
    if (!ImGui::BeginTable("##results", 4, flags, ImVec2(0, ImGui::GetContentRegionAvail().y))) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Preset", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableSetupColumn("Synth", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("Category", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("Author", ImGuiTableColumnFlags_WidthStretch, 1.6f);
    ImGui::TableHeadersRow();
    const std::string& current = m_plugin.Preset().assetId;
    for (const auto& a : v.results)
    {
        const PresetMeta m = MetaOf(a);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        const bool selected = !current.empty() && a.id == current;
        if (ImGui::Selectable((a.title + "##" + a.id).c_str(), selected, ImGuiSelectableFlags_SpanAllColumns) && !v.installing) GetPreset(a);
        if (ImGui::BeginPopupContextItem())
        {
            if (ImGui::Selectable("Open on sample.cloud")) Later([url = CloudSession::AssetPageUrl(a.id)] { platform::OpenUrl(url.c_str()); });
            ImGui::EndPopup();
        }
        if (ImGui::IsItemHovered() && !a.description.empty()) ImGui::SetTooltip("%s", a.description.c_str());
        ImGui::TableSetColumnIndex(1);
        ImGui::TextDisabled("%s", m.productName.c_str());
        ImGui::TableSetColumnIndex(2);
        ImGui::TextUnformatted(m.category.c_str());
        ImGui::TableSetColumnIndex(3);
        ImGui::TextDisabled("%s", m.author.c_str());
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
        if (v.installRetryable)
        {
            ImGui::SameLine();
            if (RetryButton("install", m_installRetry)) m_plugin.Cloud().RetryInstall();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("OK##clear")) m_plugin.Cloud().ClearInstallMessage();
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

// =====================================================================================
// Upload
// =====================================================================================

void EditorUi::OpenUpload()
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
    // a fresh form for the current sound; the choices of the last upload stay
    const std::string title = !m_plugin.Preset().title.empty() ? m_plugin.Preset().title : m_plugin.Hosted()->Desc().name + " patch";
    std::snprintf(m_upload.title, sizeof m_upload.title, "%s", title.c_str());
    m_upload.description[0] = 0;
    m_upload.rights = false;
    m_upload.error.clear();
    cloud.LoadUploadConfig();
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
    // tags: comma separated, trimmed, lower case, no repeats
    std::string t;
    auto addTag = [&] {
        while (!t.empty() && t.back() == ' ') t.pop_back();
        size_t a = 0;
        while (a < t.size() && t[a] == ' ') ++a;
        t = Lower(t.substr(a));
        if (!t.empty() && t.size() <= 40 && int64_t(u.tags.size()) < c.maxTags && std::find(u.tags.begin(), u.tags.end(), t) == u.tags.end())
            u.tags.push_back(t);
        t.clear();
    };
    for (const char* p = m_upload.tags; *p; ++p)
        if (*p == ',') addTag();
        else t += *p;
    addTag();
    if (c.authorName.empty())
    {
        u.setAuthorName = m_upload.author;
        while (!u.setAuthorName.empty() && u.setAuthorName.back() == ' ') u.setAuthorName.pop_back();
    }
    m_upload.error.clear();
    std::string error;
    if (!m_plugin.StartUpload(std::move(u), cat.phrase, cat.root, error)) m_upload.error = error;
}

void EditorUi::DrawUpload(const CloudSession::View& v)
{
    using A = CloudSession::Account;
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, ImGui::GetCursorPosY() + st.WindowPadding.y));
    ImGui::BeginChild("##upload", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PushTextWrapPos(std::min(ImGui::GetContentRegionAvail().x, 620.0f * m_scale));

    ImGui::PushFont(m_fontTitle);
    ImGui::TextUnformatted("Upload to your sample.cloud profile");
    ImGui::PopFont();
    auto* hosted = m_plugin.Hosted();
    if (hosted) ImGui::TextDisabled("The current sound of %s (%s), with a preview Chameleon plays.", hosted->Desc().name.c_str(), FormatLabel(hosted->Desc().format));
    ImGui::Spacing();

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
    else if (v.uploadConfigLoading || v.account == A::Checking)
        ImGui::TextDisabled("Loading...");
    else if (!v.uploadConfigError.empty())
    {
        ImGui::TextColored(ColV(Th().error), "%s", v.uploadConfigError.c_str());
        if (v.uploadConfigRetryable && RetryButton("uploadConfig", m_uploadConfigRetry)) m_plugin.Cloud().LoadUploadConfig();
    }
    else if (v.uploadConfigLoaded)
    {
        if (m_plugin.UploadPreparing())
        {
            ImGui::TextUnformatted("Rendering the preview...");
            if (ImGui::Button("Cancel##preview")) m_plugin.CancelUpload();
        }
        else if (v.uploading)
            ImGui::TextUnformatted(v.uploadStage.c_str());
        else if (v.uploadDone)
        {
            ImGui::TextColored(ColV(Th().accentText), "Uploaded.");
            ImGui::TextWrapped("%s", v.uploadedPublic ? "It is published: in the catalog and on your profile."
                                                      : "It is private: only you see it. Publish it on sample.cloud when it is ready.");
            if (!v.uploadedPageUrl.empty() && AccentButton("Open on sample.cloud")) Later([url = v.uploadedPageUrl] { platform::OpenUrl(url.c_str()); });
            ImGui::SameLine();
            if (ImGui::Button(v.uploadedPublic ? "Your profile" : "Your presets"))
                Later([url = v.uploadedPublic ? v.uploadConfig.profileUrl : v.uploadConfig.accountUrl] { platform::OpenUrl(url.c_str()); });
            ImGui::SameLine();
            if (ImGui::Button("Upload another")) OpenUpload();
        }
        else
            DrawUploadForm(v);

        if (!m_plugin.UploadPrepareError().empty() && !v.uploading && !v.uploadDone)
            ImGui::TextColored(ColV(Th().error), "%s", m_plugin.UploadPrepareError().c_str());
        if (!v.uploadError.empty())
        {
            ImGui::TextColored(ColV(Th().error), "%s", v.uploadError.c_str());
            if (v.uploadRetryable && RetryButton("upload", m_uploadRetry)) m_plugin.Cloud().RetryUpload();
            if (v.uploadNeedsSignIn && AccentButton("Sign in again")) m_plugin.Cloud().SignInForUploads();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
}

void EditorUi::DrawUploadForm(const CloudSession::View& v)
{
    const UploadConfig& c = v.uploadConfig;
    const float fieldW = std::min(ImGui::GetContentRegionAvail().x, 520.0f * m_scale);
    auto label = [&](const char* text) {
        ImGui::Spacing();
        ImGui::PushFont(m_fontLabel);
        ImGui::TextDisabled("%s", text);
        ImGui::PopFont();
    };
    if (!c.emailVerified)
    {
        ImGui::TextWrapped("Confirm your email address on sample.cloud first: uploads need it.");
        if (ImGui::Button("Open your account")) Later([url = c.accountUrl] { platform::OpenUrl(url.c_str()); });
        return;
    }
    if (m_upload.license >= int(c.licenses.size())) m_upload.license = 0;
    if (m_upload.category >= int(c.categories.size())) m_upload.category = -1;
    if (!m_upload.authorFilled && c.authorName.empty())
    {
        std::snprintf(m_upload.author, sizeof m_upload.author, "%s", c.accountName.c_str());
        m_upload.authorFilled = true;
    }

    label("TITLE");
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputText("##title", m_upload.title, size_t(std::min<int64_t>(int64_t(sizeof m_upload.title), c.titleChars + 1)));

    label("CATEGORY");
    ImGui::SetNextItemWidth(fieldW * 0.5f);
    if (ImGui::BeginCombo("##category", m_upload.category < 0 ? "Choose..." : c.categories[size_t(m_upload.category)].name.c_str()))
    {
        for (int i = 0; i < int(c.categories.size()); ++i)
            if (ImGui::Selectable(c.categories[size_t(i)].name.c_str(), i == m_upload.category)) m_upload.category = i;
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("sets what the preview plays");

    label("TAGS");
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputTextWithHint("##tags", "warm, analog, evolving", m_upload.tags, sizeof m_upload.tags);

    label("DESCRIPTION");
    ImGui::InputTextMultiline("##description", m_upload.description, size_t(std::min<int64_t>(int64_t(sizeof m_upload.description), c.descriptionChars + 1)),
                              ImVec2(fieldW, ImGui::GetTextLineHeight() * 4.0f + ImGui::GetStyle().FramePadding.y * 2));

    label("LICENSE");
    ImGui::SetNextItemWidth(fieldW * 0.5f);
    if (!c.licenses.empty() && ImGui::BeginCombo("##license", c.licenses[size_t(m_upload.license)].title.c_str()))
    {
        for (int i = 0; i < int(c.licenses.size()); ++i)
            if (ImGui::Selectable(c.licenses[size_t(i)].title.c_str(), i == m_upload.license)) m_upload.license = i;
        ImGui::EndCombo();
    }
    if (!c.licenses.empty() && !c.licenses[size_t(m_upload.license)].summary.empty())
        ImGui::TextDisabled("%s", c.licenses[size_t(m_upload.license)].summary.c_str());

    label("AUTHOR");
    ImGui::SetNextItemWidth(fieldW * 0.5f);
    if (c.authorName.empty())
    {
        ImGui::InputText("##author", m_upload.author, sizeof m_upload.author);
        ImGui::SameLine();
        ImGui::TextDisabled("saved to your account for every upload");
    }
    else
    {
        char shown[96];
        std::snprintf(shown, sizeof shown, "%s", c.authorName.c_str());
        ImGui::BeginDisabled();
        ImGui::InputText("##authorSet", shown, sizeof shown, ImGuiInputTextFlags_ReadOnly);
        ImGui::EndDisabled();
        ImGui::SameLine();
        // the account page's profile section: where the credit is changed
        const std::string account = c.accountUrl.substr(0, c.accountUrl.find('#')) + "#public-profile";
        if (ImGui::Button("Change on sample.cloud")) Later([account] { platform::OpenUrl(account.c_str()); });
    }

    ImGui::Spacing();
    ImGui::Checkbox("Make it public now", &m_upload.makePublic);
    ImGui::SameLine();
    ImGui::TextDisabled(m_upload.makePublic ? "in the catalog and on your profile" : "only you see it until you publish it");
    ImGui::Checkbox("I made this preset or may share it under this license", &m_upload.rights);

    if (c.quotaBytes > 0)
        ImGui::TextDisabled("%s of %s used, %lld of %lld uploads today", FormatSize(c.usedBytes).c_str(), FormatSize(c.quotaBytes).c_str(),
                            static_cast<long long>(c.uploadsToday), static_cast<long long>(c.uploadsPerDay));

    std::string title = m_upload.title;
    while (!title.empty() && title.back() == ' ') title.pop_back();
    const bool authorOk = !c.authorName.empty() || m_upload.author[0] != 0;
    const bool ready = !title.empty() && m_upload.category >= 0 && !c.licenses.empty() && m_upload.rights && authorOk;
    ImGui::Spacing();
    ImGui::BeginDisabled(!ready);
    if (AccentButton("Upload##submit", ImVec2(120.0f * m_scale, 0))) SubmitUpload(v);
    ImGui::EndDisabled();
    if (!ready && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", title.empty() ? "Give it a title" : m_upload.category < 0 ? "Choose a category" : !authorOk ? "Fill in the author name"
                                                                                                             : "Confirm you may share it");
    if (!m_upload.error.empty()) ImGui::TextColored(ColV(Th().error), "%s", m_upload.error.c_str());
}

// =====================================================================================
// Settings
// =====================================================================================

void EditorUi::DrawSettings()
{
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SetCursorPos(ImVec2(st.WindowPadding.x, ImGui::GetCursorPosY() + st.WindowPadding.y));
    ImGui::BeginChild("##settings", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    Settings s = GetSettings();
    bool changed = false;

    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("PRESET FILE");
    ImGui::PopFont();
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
    ImGui::SameLine();
    ImGui::TextDisabled(".fxp, .fxb, .vstpreset, .odin, .mlprog, .sxsnp, .ff2preset, .xml, .json; or drop one on the window");

    ImGui::Spacing();
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("WHEN A SYNTH IS INSTALLED AS CLAP AND VST3, LOAD");
    ImGui::PopFont();
    const bool vst3 = s.preferFormat == "vst3";
    if (ImGui::RadioButton("CLAP", !vst3))
    {
        s.preferFormat = "clap";
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("VST3", vst3))
    {
        s.preferFormat = "vst3";
        changed = true;
    }

    ImGui::Spacing();
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("AI ASSISTANTS (MCP)");
    ImGui::PopFont();
    bool mcpChanged = false;
    if (ImGui::Checkbox("Let AI assistants on this computer design sounds on the hosted synth", &s.mcpEnabled)) mcpChanged = true;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Starts an MCP server on 127.0.0.1: an assistant that has the token can list and set the synth's parameters,\n"
                          "render notes and read their analysis, keep snapshots and load another synth.");
    if (m_mcpPortEdit == 0) m_mcpPortEdit = s.mcpPort;
    ImGui::SetNextItemWidth(110.0f * m_scale);
    ImGui::InputInt("Port##mcp", &m_mcpPortEdit, 0, 0);
    if (ImGui::IsItemDeactivatedAfterEdit())
    {
        m_mcpPortEdit = std::clamp(m_mcpPortEdit, 1024, 65535);
        if (m_mcpPortEdit != s.mcpPort)
        {
            s.mcpPort = m_mcpPortEdit;
            mcpChanged = true;
        }
    }
    if (s.mcpEnabled && !s.mcpToken.empty())
    {
        const auto status = mcp::Server::Instance().GetStatus();
        ImGui::SameLine();
        if (status.running)
        {
            ImGui::TextColored(ColV(Th().ok), "Running at http://127.0.0.1:%d/mcp", status.port);
            if (status.calls > 0)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("%llu calls%s%s", static_cast<unsigned long long>(status.calls), status.lastClient.empty() ? "" : ", last from ",
                                    status.lastClient.c_str());
            }
        }
        else
            ImGui::TextColored(ColV(Th().warn), "Not running: %s", status.error.empty() ? "starting" : status.error.c_str());
        const std::string url = "http://127.0.0.1:" + std::to_string(s.mcpPort) + "/mcp";
        if (ImGui::Button("Copy the Claude Code command"))
            ImGui::SetClipboardText(("claude mcp add --transport http chameleon " + url + " --header \"Authorization: Bearer " + s.mcpToken + "\"").c_str());
        ImGui::SameLine();
        if (ImGui::Button("Copy the token")) ImGui::SetClipboardText(s.mcpToken.c_str());
        ImGui::SameLine();
        if (ImGui::Button("New token"))
        {
            s.mcpToken = mcp::NewToken(); // connected assistants need the new one
            mcpChanged = true;
        }
        ImGui::TextDisabled("Other MCP clients: Streamable HTTP at %s, header \"Authorization: Bearer <token>\".", url.c_str());
    }

    ImGui::Spacing();
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("PLUGIN FOLDERS");
    ImGui::PopFont();
    for (const auto& f : PluginRegistry::Folders(host::Format::Clap)) ImGui::TextDisabled("CLAP  %s", f.c_str());
    for (const auto& f : PluginRegistry::Folders(host::Format::Vst3)) ImGui::TextDisabled("VST3  %s", f.c_str());
    for (size_t i = 0; i < s.pluginFolders.size(); ++i)
    {
        ImGui::TextUnformatted(s.pluginFolders[i].c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton(("Remove##f" + std::to_string(i)).c_str()))
        {
            s.pluginFolders.erase(s.pluginFolders.begin() + std::ptrdiff_t(i));
            changed = true;
            break;
        }
    }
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

    ImGui::Spacing();
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("PLUGINS FOUND");
    ImGui::PopFont();
    const auto snap = PluginRegistry::Instance().Read();
    ImGui::BeginDisabled(snap.scanning);
    if (ImGui::Button("Scan again")) PluginRegistry::Instance().Scan(true);
    ImGui::SameLine();
    if (ImGui::Button("Retry blocked plugins")) PluginRegistry::Instance().Scan(true, true);
    ImGui::EndDisabled();
    if (snap.scanning)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("Scanning %d/%d: %s", snap.done, snap.total, fs::u8path(snap.current).filename().u8string().c_str());
    }
    if (ImGui::BeginTable("##modules", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
    {
        ImGui::TableSetupColumn("Plugin", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Format", ImGuiTableColumnFlags_WidthStretch, 0.6f);
        ImGui::TableSetupColumn("Vendor / version", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableHeadersRow();
        for (const auto& e : snap.entries)
        {
            if (!e.ok)
            {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(fs::u8path(e.path).filename().u8string().c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", e.path.c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::TextDisabled("%s", FormatLabel(e.format));
                ImGui::TableSetColumnIndex(3);
                ImGui::TextColored(ColV(Th().warn), "Blocked: %s", e.error.c_str());
                continue;
            }
            for (const auto& d : e.plugins)
            {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(d.name.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s", d.path.c_str(), d.id.c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::TextDisabled("%s", FormatLabel(d.format));
                ImGui::TableSetColumnIndex(2);
                ImGui::TextDisabled("%s %s", d.vendor.c_str(), d.version.c_str());
                ImGui::TableSetColumnIndex(3);
                const InstalledProduct* p = ProductOf(m_installed, d);
                if (p)
                    ImGui::TextColored(ColV(Th().ok), "Presets on sample.cloud");
                else
                    ImGui::TextDisabled(d.instrument ? "Instrument" : "Effect (not offered)");
            }
        }
        ImGui::EndTable();
    }

    ImGui::Spacing();
    ImGui::PushFont(m_fontLabel);
    ImGui::TextDisabled("ACCOUNT");
    ImGui::PopFont();
    m_plugin.Cloud().Read([&](const CloudSession::View& v) {
        if (v.account == CloudSession::Account::SignedIn)
        {
            ImGui::AlignTextToFramePadding();
            ImGui::Text("Signed in as %s (shared with SampleCloud Player)", v.userName.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Sign out")) Later([this] { m_plugin.Cloud().SignOut(); });
        }
        else
            ImGui::TextDisabled("Not signed in");
    });
    ImGui::Spacing();
    ImGui::TextDisabled("%s %s, (c) %s %s. Presets: see each preset's page on sample.cloud for its author and license.", SCC_NAME, SCC_VERSION,
                        SCC_YEAR, SCC_VENDOR);
    if (!m_settingsError.empty()) ImGui::TextColored(ColV(Th().error), "%s", m_settingsError.c_str());
    if (changed || mcpChanged) m_settingsError = SetSettings(s) ? std::string() : "Could not save the settings to " + SettingsFilePath();
    if (mcpChanged) McpHub::Instance().ApplySettings(); // makes the token on the first enable
    ImGui::EndChild();
}

} // namespace scc
