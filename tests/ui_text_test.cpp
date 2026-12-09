// The interface's translation (openrts_text, ui/src/text*.cpp): Russian by
// key, ids kept, English and unknown text passed through, printf formats; the
// Russian texts keep their keys' conversions, and the server's keys all have
// their Russian.
#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "../viewer/src/ui_text.hpp"

namespace {

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

// A printf format's conversions in order ("%u", "%.0f" -> "f", ...): the
// length modifier and the conversion, flags and widths aside; a % that
// starts no conversion ("100%: ") is text.
std::vector<std::string> conversions(const std::string_view format) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%') continue;
        ++i;
        if (i < format.size() && format[i] == '%') continue;
        while (i < format.size() && std::string_view("-+ #0123456789.*").find(format[i]) != std::string_view::npos) ++i;
        std::string conversion;
        while (i < format.size() && std::string_view("hlzjtL").find(format[i]) != std::string_view::npos) conversion += format[i++];
        if (i >= format.size() || std::string_view("diouxXeEfFgGaAcspn").find(format[i]) == std::string_view::npos) continue;
        conversion += format[i];
        out.push_back(conversion);
    }
    return out;
}

// Letters outside the printf conversions: words to translate.
bool has_words(const std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%') {
            ++i;
            while (i < text.size() && std::string_view("-+ #0123456789.*hlzjtL").find(text[i]) != std::string_view::npos) ++i;
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(text[i]))) return true;
    }
    return false;
}

// The keys of tr("...") and trf("...") in a source file, as the strings
// they are (escapes resolved).
std::vector<std::string> keys_in(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::string> out;
    for (std::size_t at = 0; (at = text.find("tr", at)) != std::string::npos; at += 2) {
        if (at > 0 && (std::isalnum(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '_')) continue;
        std::size_t i = at + 2;
        if (i < text.size() && text[i] == 'f') ++i;
        if (i >= text.size() || text[i] != '(') continue;
        ++i;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        if (i >= text.size() || text[i] != '"') continue;
        std::string key;
        // Literals side by side are one string ("..." "...").
        while (i < text.size() && text[i] == '"') {
            for (++i; i < text.size() && text[i] != '"'; ++i) {
                if (text[i] != '\\' || i + 1 >= text.size()) {
                    key += text[i];
                    continue;
                }
                const char next = text[++i];
                key += next == 'n' ? '\n' : next == 't' ? '\t' : next;
            }
            ++i;
            while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        }
        out.push_back(key);
    }
    return out;
}

} // namespace

int main() {
    using namespace openrts::viewer;
    set_ui_language(UiLanguage::russian);
    check(std::strcmp(tr("Teleport here"), "Телепортироваться сюда") == 0, "a key gives its Russian text (UTF-8)");
    set_ui_language(UiLanguage::ukrainian);
    check(std::strcmp(tr("Language"), "Мова") == 0, "Ukrainian language selection translates the interface");
    check(std::strcmp(tr("Save"), "Зберегти") == 0, "Ukrainian common UI text");
    check(std::strcmp(tr("Emergency opening"), "Аварійне відкриття") == 0, "Ukrainian crossing emergency control");
    check(std::strcmp(tr("White moon light"), "Білий місячний вогонь") == 0, "Ukrainian crossing road signal indication");
    // Every visible crossing-panel and dispatcher-button label must be Ukrainian;
    // this prevents a mixed English/Russian/Ukrainian crossing desk.
    const char* crossing_keys[] = {
        "Crossing", "Crossing control", "Open the crossing desk", "Crossings", "Open crossing control",
        "Hide crossing control", "Filter crossings by UID or object name", "Approach even", "Approach odd",
        "No train on approach", "Train approaching; parity not identified",
        "Even/odd approach direction is not available from the current route telemetry",
        "Crossing lights", "Crossing lights active", "Crossing lights off", "Flashing", "Warning flashing",
        "Normal / not flashing", "Battery", "Battery telemetry unavailable", "Signal Z2",
        "Protective signal enabled", "Protective signal not enabled",
        "Lamp failure detection is not connected to simulator telemetry", "Closed", "Crossing open",
        "PROTECTIVE SIGNALS: STOP - LOCKED", "Block protecting signals", "Signal: Open",
        "Signal: Automatic block", "Signal: Close / STOP", "Signal modes require dispatcher control",
        "Warning before closing", "Train on crossing", "Manual mode", "Automatic mode", "Automatic control",
        "Opening is blocked while a train has authority, approaches, or occupies the crossing",
        "No crossings found on this route", "Loading crossings...", "Train approaches", "Event log",
        "No crossing events yet", "Manual closing is blocked while a train is on the crossing",
        "Close crossing", "Open crossing", "Barriers lowering", "Barriers raised", "Barriers raising",
        "Barrier position", "Road signal", "Red lights", "White moon light", "Sound warning",
        "Emergency opening is blocked while a train approaches or occupies the crossing", "Emergency opening",
        "Confirm emergency opening", "This will keep the protecting train signal at STOP while emergency mode is active.",
        "Emergency mode", "Reset emergency mode", "Crossing %u: warning started", "Crossing %u: barriers closing",
        "Crossing %u: barriers fully closed", "Crossing %u: barriers opening", "Crossing %u: fully open",
        "Crossing %u: emergency opening", "Crossing %u: emergency mode reset"
    };
    for (const char* crossing_key : crossing_keys)
        check(std::strcmp(tr(crossing_key), crossing_key) != 0,
              std::string("Ukrainian crossing translation missing: ") + crossing_key);
    check(std::strcmp(tr("Untranslated test key"), "Untranslated test key") == 0, "untranslated Ukrainian keys fall back to English");
    set_ui_language(UiLanguage::russian);
    check(std::strcmp(tr("Track control (Ctrl+Alt+F7)###track_control"), "Трек-контроль (Ctrl+Alt+F7)###track_control") == 0,
          "a window title keeps its ### id");
    check(std::strcmp(tr("Override %s%s##%u"), "Переопределить %s%s##%u") == 0, "a format with an id");
    const char* unknown = "no such text in the table";
    check(tr(unknown) == unknown, "unknown text comes back as it is");
    check(trf("path %s set", "kuban.pat") == "маршрут kuban.pat задан", "trf translates and formats");
    set_ui_language(UiLanguage::russian);
    check(std::strcmp(tr("Emergency opening"), "Аварийное открытие") == 0, "Russian crossing emergency control");
    check(std::strcmp(tr("Barriers raising"), "Шлагбаумы поднимаются") == 0, "Russian barrier movement status");
    set_ui_language(UiLanguage::english);
    check(std::strcmp(tr("Emergency opening"), "Emergency opening") == 0, "English crossing emergency control");
    const char* key = "Teleport here";
    check(tr(key) == key, "English: the key itself");
    check(trf("path %s set", "a") == "path a set", "English trf");
    set_ui_language(UiLanguage::russian);
    // The consist search: Cyrillic case and Latin letters for Cyrillic ones.
    const auto finds = [](const char* name, const char* typed) { return search_form(name).find(search_form(typed)) != std::string::npos; };
    check(finds("2ЭС6-114", "2эс6") && finds("2ЭС6-114", "2es6") && finds("2эс6-126 162Б", "2ЭС6-126"), "2ES6 by either case or alphabet");
    check(finds("ВЛ80с-606", "vl80s") && finds("ЧС4т-500", "chs4") && finds("mdd VL80s-606", "vl80"), "VL80s, ChS4t, Latin names");
    check(!finds("2ЭС6-114", "2es5"), "and not another");

    // A long line formatted in full (the server's log lines with lists).
    const std::string many(900, 'x');
    check(trf("other trains stand on the way: %s", many.c_str()).size() > 900, "trf: a line longer than its buffer");

    // Every Russian text keeps its key's printf conversions in their order:
    // trf formats the Russian with the key's arguments.
    for (const auto& [english, russian] : openrts::ui::russian_texts()) {
        if (conversions(english) != conversions(russian))
            check(false, "conversions differ: \"" + std::string(english) + "\" / \"" + std::string(russian) + "\"");
    }

    // Every key the code writes has its Russian text: the server's (its
    // messages and log in Russian, 2026-12-03), the game's (its interface,
    // its log in the console, Ctrl+F2). A "label##id" key needs its label's;
    // a key with no words but its conversions ("%s ×##inc%zu") needs none.
    std::set<std::string_view> known;
    for (const auto& [english, russian] : openrts::ui::russian_texts()) known.insert(english);
    const std::filesystem::path root = OPENRTS_SOURCE_DIR;
    std::size_t missing = 0;
    for (const char* folder : {"server/src", "viewer/src", "renderer/src", "audio/src", "trainplugin/src", "editor/src", "mcp/src"}) {
        for (const auto& entry : std::filesystem::directory_iterator(root / folder)) {
            if (entry.path().extension() != ".cpp") continue;
            for (const auto& written : keys_in(entry.path())) {
                const auto hashes = written.find("##");
                const std::string label = hashes == std::string::npos || hashes == 0 ? written : written.substr(0, hashes);
                if (!has_words(label) || known.contains(written) || known.contains(label)) continue;
                check(false, "no Russian for \"" + written + "\" (" + entry.path().filename().string() + ")");
                ++missing;
            }
        }
    }
    if (missing > 0) std::cerr << missing << " keys with no Russian\n";

    if (failures == 0) std::cout << "ui text: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
