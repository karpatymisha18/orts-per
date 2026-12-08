#include "assets_window.hpp"
#include "project_work.hpp"

#include <openrts/ui/text.hpp>

#include <imgui.h>

#include <algorithm>
#include <cctype>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace openrts::editor {

using ui::tr;
using ui::trf;

namespace {

[[nodiscard]] std::string lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

[[nodiscard]] const char* layer_name(const core::VfsLayer layer) {
    switch (layer) {
    case core::VfsLayer::base_pack: return tr("base pack");
    case core::VfsLayer::folder: return tr("installation");
    case core::VfsLayer::patch_pack: return tr("patch pack");
    case core::VfsLayer::mod: return tr("mod");
    }
    return "";
}

[[nodiscard]] std::string size_text(const std::uint64_t bytes) {
    char text[32];
    if (bytes >= 1024 * 1024) std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    else if (bytes >= 1024) std::snprintf(text, sizeof text, "%.1f KB", static_cast<double>(bytes) / 1024.0);
    else std::snprintf(text, sizeof text, "%llu B", static_cast<unsigned long long>(bytes));
    return text;
}

void relist(AssetsBrowser& browser, const core::Vfs& vfs) {
    browser.rows.clear();
    browser.chosen = -1;
    auto entries = vfs.list(browser.folder);
    std::sort(entries.begin(), entries.end(), [](const core::VfsEntry& a, const core::VfsEntry& b) {
        if (a.directory != b.directory) return a.directory;
        return a.path.key() < b.path.key();
    });
    for (auto& entry : entries) {
        std::string source;
        if (!entry.directory) {
            if (const auto origin = vfs.origin(entry.path)) source = std::string(layer_name(origin->layer)) + ": " + origin->source_name;
        }
        browser.rows.push_back({std::move(entry), std::move(source)});
    }
    browser.listed = browser.folder;
    browser.listed_generation = vfs.generation();
    browser.listed_vfs = &vfs;
}

void show_in_explorer([[maybe_unused]] const std::filesystem::path& file) {
#ifdef _WIN32
    const std::wstring arguments = L"/select,\"" + file.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
#endif
}

std::string utf8(const std::filesystem::path& path) {
    const auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

void draw_project_sources(AssetsBrowser& browser, ProjectWork& work) {
    namespace fs = std::filesystem;
    const auto& project = *work.project();
    const auto content = project.content();
    // Listed again each second (a build or the watcher may change them).
    const auto now = static_cast<std::uint64_t>(ImGui::GetTime());
    if (browser.sources.empty() || browser.sources_listed_at != now) {
        browser.sources.clear();
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(content, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            auto relative = utf8(fs::relative(it->path(), content, ec));
            if (relative.find(".tmp-") != std::string::npos || lower(relative).ends_with(".import.json5")) continue;
            browser.sources.push_back(std::move(relative));
        }
        std::sort(browser.sources.begin(), browser.sources.end());
        browser.sources_listed_at = now;
    }
    if (ImGui::SmallButton(work.building() ? tr("Building...") : tr("Build (Ctrl+B)")) && !work.building()) work.build();
    ImGui::SameLine();
    ImGui::Checkbox(tr("Build when a file changes"), &work.auto_build);
    ImGui::SameLine();
    if (ImGui::SmallButton(tr("Open the built route's folder"))) show_in_explorer(work.output() / "route.orc");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##sources_filter", tr("Filter by name"), browser.source_filter, sizeof browser.source_filter);
    const std::string filter = lower(browser.source_filter);
    const float log_height = ImGui::GetTextLineHeightWithSpacing() * 3.0f;
    if (ImGui::BeginTable("##sources_table", 2, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV,
                          {0.0f, -log_height})) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(tr("Source (Content/)"), ImGuiTableColumnFlags_WidthStretch, 0.55f);
        ImGui::TableSetupColumn(tr("State"), ImGuiTableColumnFlags_WidthStretch, 0.45f);
        ImGui::TableHeadersRow();
        for (std::size_t i = 0; i < browser.sources.size(); ++i) {
            const auto& source = browser.sources[i];
            if (!filter.empty() && lower(source).find(filter) == std::string::npos) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const std::string label = source + "##source" + std::to_string(i);
            ImGui::Selectable(label.c_str(), false, ImGuiSelectableFlags_SpanAllColumns);
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem(tr("Import again"), nullptr, false, !work.building())) work.build({source}, true);
                if (ImGui::MenuItem(tr("Show in Explorer"))) show_in_explorer(content / std::filesystem::path(std::u8string(source.begin(), source.end())));
                if (ImGui::MenuItem(tr("Copy the path"))) ImGui::SetClipboardText(source.c_str());
                ImGui::EndPopup();
            }
            ImGui::TableNextColumn();
            const auto view = work.source(source);
            using State = project::SourceState::State;
            if (!view.known) ImGui::TextDisabled("%s", view.stale ? tr("new, not built") : tr("not built in this run"));
            else if (view.state == State::failed) ImGui::TextColored({1.0f, 0.45f, 0.4f, 1.0f}, "%s", trf("error: %s", view.message.c_str()).c_str());
            else if (view.stale) ImGui::TextColored({1.0f, 0.8f, 0.3f, 1.0f}, "%s", tr("changed, build again"));
            else if (view.state == State::carried) ImGui::TextUnformatted(tr("copied as it is"));
            else if (view.state == State::skipped) ImGui::TextUnformatted(tr("built (unchanged)"));
            else ImGui::TextUnformatted(tr("built"));
        }
        ImGui::EndTable();
    }
    // The project's last lines.
    const auto first = work.log.size() > 3 ? work.log.size() - 3 : 0;
    for (auto i = first; i < work.log.size(); ++i) ImGui::TextWrapped("%s", work.log[i].c_str());
}

} // namespace

void draw_assets_window(const char* title, bool* open, AssetsBrowser& browser, const core::Vfs* vfs, ProjectWork* work) {
    ImGui::SetNextWindowSize({620.0f, 320.0f}, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(title, open)) {
        ImGui::End();
        return;
    }
    if (work && work->project()) {
        if (!ImGui::BeginTabBar("##assets_tabs")) {
            ImGui::End();
            return;
        }
        // The tabs choose; what they show follows the bar.
        const std::string project_tab = trf("Project %s", work->project()->id.c_str()) + "###assets_project";
        const bool sources = ImGui::BeginTabItem(project_tab.c_str());
        if (sources) ImGui::EndTabItem();
        if (ImGui::BeginTabItem(tr("The game's files###assets_vfs"))) ImGui::EndTabItem();
        ImGui::EndTabBar();
        if (sources) {
            draw_project_sources(browser, *work);
            ImGui::End();
            return;
        }
    }
    if (!vfs) {
        ImGui::TextDisabled("%s", tr("No files: the scene has no file system."));
        ImGui::End();
        return;
    }
    if (browser.listed_vfs != vfs || browser.listed.key() != browser.folder.key() || browser.listed_generation != vfs->generation())
        relist(browser, *vfs);
    // Where: a button per folder up the path.
    if (ImGui::SmallButton(tr("Root##assets_root"))) browser.folder = {};
    {
        std::string so_far;
        const std::string& path = browser.folder.str();
        std::size_t at = 0;
        while (at < path.size()) {
            const auto slash = path.find('/', at);
            const auto part = path.substr(at, slash == std::string::npos ? std::string::npos : slash - at);
            so_far += (so_far.empty() ? "" : "/") + part;
            ImGui::SameLine();
            ImGui::TextDisabled("/");
            ImGui::SameLine();
            const std::string label = part + "##crumb" + so_far;
            if (ImGui::SmallButton(label.c_str())) {
                if (auto parsed = core::VirtualPath::parse(so_far)) browser.folder = *parsed;
            }
            if (slash == std::string::npos) break;
            at = slash + 1;
        }
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##assets_filter", tr("Filter by name"), browser.filter, sizeof browser.filter);
    const std::string filter = lower(browser.filter);
    ImGui::TextDisabled("%s", tr("Double click: into a folder. Files from GLOBAL, TRAINS and packs are read only here."));
    if (ImGui::BeginTable("##assets_table", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(tr("Name"), ImGuiTableColumnFlags_WidthStretch, 0.5f);
        ImGui::TableSetupColumn(tr("Size"), ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableSetupColumn(tr("From"), ImGuiTableColumnFlags_WidthStretch, 0.4f);
        ImGui::TableHeadersRow();
        std::optional<core::VirtualPath> enter;
        if (!browser.folder.empty()) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(tr(".. (up)##assets_up"), false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)
                && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                enter = browser.folder.parent();
        }
        for (int i = 0; i < static_cast<int>(browser.rows.size()); ++i) {
            const auto& row = browser.rows[static_cast<std::size_t>(i)];
            const auto name = std::string(row.entry.path.filename());
            if (!filter.empty() && lower(name).find(filter) == std::string::npos) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const std::string label = (row.entry.directory ? "[" + name + "]" : name) + "##asset" + std::to_string(i);
            if (ImGui::Selectable(label.c_str(), browser.chosen == i, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                browser.chosen = i;
                if (row.entry.directory && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) enter = row.entry.path;
            }
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem(tr("Copy the path"))) ImGui::SetClipboardText(row.entry.path.str().c_str());
                // A file on disk (not in a pack): its place shown.
                const auto origin = row.entry.directory ? std::nullopt : vfs->origin(row.entry.path);
                const bool on_disk = origin && !origin->archive;
                if (ImGui::MenuItem(tr("Show in Explorer"), nullptr, false, on_disk)) show_in_explorer(origin->location);
                ImGui::EndPopup();
            }
            ImGui::TableNextColumn();
            if (!row.entry.directory) ImGui::TextUnformatted(size_text(row.entry.size).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(row.source.c_str());
        }
        ImGui::EndTable();
        if (enter) browser.folder = *enter;
    }
    ImGui::End();
}

} // namespace openrts::editor
