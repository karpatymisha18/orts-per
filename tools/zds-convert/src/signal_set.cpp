#include "signal_set.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>

#include "msts_text.hpp"

#include <openrts/formats/shape_binary.hpp>
#include <openrts/formats/shape_file.hpp>
#include <openrts/formats/signal_config.hpp>

namespace openrts::zds {
namespace {

namespace fs = std::filesystem;

[[nodiscard]] std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

[[nodiscard]] std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

// A file or folder of `folder` whatever its letters' case.
[[nodiscard]] fs::path find(const fs::path& folder, const std::string& name) {
    std::error_code error;
    if (fs::exists(folder / name, error)) return folder / name;
    const auto wanted = lower(name);
    for (const auto& entry : fs::directory_iterator(folder, error)) {
        if (lower(utf8(entry.path().filename())) == wanted) return entry.path();
    }
    return {};
}

[[nodiscard]] std::string read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return in ? std::string(std::istreambuf_iterator<char>(in), {}) : std::string{};
}

// The styles: Kuban_RTS's. Every main-track signal ZDS has (block, home,
// exit, route, semi-automatic block) as its three-light block signal
// (Ж-З-К, the aspects by the blocks ahead): the converted route has its main
// tracks only, so a home signal's diverging route and an exit's
// dispatcher are not there yet.
const std::map<std::string, SignalStyle>& wanted_styles() {
    static const std::map<std::string, SignalStyle> styles{
        {"main", {.shape = "T_Signal_Head_YGR-new.s", .sub_objects = 1, .heads = {{0, "T_Head_YGR-new"}}, .side = 3.1}},
        {"shunting", {.shape = "T_Signal_Small_WB-new.s", .sub_objects = 1, .heads = {{0, "T_Small_WB-new"}}, .side = 2.4}},
    };
    return styles;
}

bool copy_file(const fs::path& from, const fs::path& to, std::vector<std::string>& notes) {
    std::error_code error;
    fs::create_directories(to.parent_path(), error);
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, error);
    if (!error) note_written(to);
    if (error) notes.push_back("signals: " + utf8(from) + " not copied: " + error.message());
    return !error;
}

[[nodiscard]] std::string trim(std::string text) {
    const auto a = text.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
    if (a == std::string::npos) return {};
    const auto b = text.find_last_not_of(" \t\r\n");
    return text.substr(a, b - a + 1);
}

[[nodiscard]] std::vector<std::string> words(const std::string& text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < text.size()) {
        const auto a = text.find_first_not_of(" \t", at);
        if (a == std::string::npos) break;
        const auto b = text.find_first_of(" \t", a);
        out.push_back(text.substr(a, b == std::string::npos ? std::string::npos : b - a));
        at = b == std::string::npos ? text.size() : b;
    }
    return out;
}

// A ZDS signal config (docs.zdsimulator.com/routes/signals): key=value,
// ';' a comment; lens.<id>=X Y Z colour [size] [DistScale];
// aspect.<aspect>[<flag>]=<lens>[:colour][*] ... (empty: dark; @<aspect>:
// as that one); offset=X Y Z [angle]. X right of the way its trains run, Y
// along it (the face looks back, -Y), Z up from the rail head.
struct ZdsLens {
    double x{}, y{}, z{};
    std::string colour;
    double size = 1.0;
};

struct ZdsSignalConfig {
    std::map<std::string, ZdsLens> lenses;
    std::map<std::string, std::string> aspects; // "red", "red[4]" -> its value
    double offset_x{}, offset_y{}, offset_z{}, turn{};
};

[[nodiscard]] ZdsSignalConfig parse_zds_signal_config(const std::string& bytes) {
    ZdsSignalConfig config;
    std::string line;
    std::size_t at = 0;
    while (at <= bytes.size()) {
        const auto end = bytes.find('\n', at);
        line = bytes.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = end == std::string::npos ? bytes.size() + 1 : end + 1;
        if (const auto comment = line.find(';'); comment != std::string::npos) line.erase(comment);
        line = trim(line);
        const auto equals = line.find('=');
        if (line.empty() || equals == std::string::npos) continue;
        const auto key = trim(line.substr(0, equals));
        const auto value = trim(line.substr(equals + 1));
        const auto v = words(value);
        const auto number = [&](const std::size_t i) { return i < v.size() ? std::atof(v[i].c_str()) : 0.0; };
        if (key.starts_with("lens.") && v.size() >= 4) {
            config.lenses[key.substr(5)] = {.x = number(0), .y = number(1), .z = number(2), .colour = lower(v[3]), .size = v.size() >= 5 ? number(4) : 1.0};
        } else if (key.starts_with("aspect.")) {
            config.aspects[key.substr(7)] = value;
        } else if (key == "offset") {
            config.offset_x = number(0);
            config.offset_y = number(1);
            config.offset_z = number(2);
            config.turn = number(3) * 3.14159265358979323846 / 180.0;
        }
    }
    return config;
}

// An aspect's lights for a flag: its variant whose text the flag holds (the
// longest), else its own; ZDS's fallbacks for one not given; @<aspect> as
// that one. Each light: its lens, its colour, flashing.
struct ZdsLight {
    std::string lens, colour;
    bool flashing = false;
};

[[nodiscard]] std::vector<ZdsLight> aspect_lights(const ZdsSignalConfig& config, const std::string& aspect, const std::string& flag, int depth = 0) {
    if (depth > 8) return {};
    const std::string* value = nullptr;
    std::size_t best = 0;
    for (const auto& [key, text] : config.aspects) {
        if (key == aspect && !value) value = &text;
        if (key.size() > aspect.size() + 2 && key.starts_with(aspect + "[") && key.back() == ']') {
            const auto variant = key.substr(aspect.size() + 1, key.size() - aspect.size() - 2);
            if (!variant.empty() && flag.find(variant) != std::string::npos && variant.size() > best) {
                best = variant.size();
                value = &text;
            }
        }
    }
    if (!value) {
        static const std::map<std::string, std::string> fallback{
            {"green_clear", "green"},       {"two_yellow_flash", "two_yellow"}, {"two_yellow", "yellow"}, {"yellow_flash", "green"},
            {"red_invite", "red"},          {"white", "red"},                   {"blue", "red"},
        };
        const auto it = fallback.find(aspect);
        return it == fallback.end() ? std::vector<ZdsLight>{} : aspect_lights(config, it->second, flag, depth + 1);
    }
    if (value->starts_with("@")) return aspect_lights(config, trim(value->substr(1)), flag, depth + 1);
    std::vector<ZdsLight> lights;
    for (auto word : words(*value)) {
        ZdsLight light;
        if (!word.empty() && word.back() == '*') {
            light.flashing = true;
            word.pop_back();
        }
        if (const auto colon = word.find(':'); colon != std::string::npos) {
            light.colour = lower(word.substr(colon + 1));
            word.erase(colon);
        }
        light.lens = word;
        const auto lens = config.lenses.find(word);
        if (lens == config.lenses.end()) continue;
        if (light.colour.empty()) light.colour = lens->second.colour;
        lights.push_back(light);
    }
    return lights;
}

[[nodiscard]] std::string colour_name(const std::string& colour) {
    if (colour == "red") return "Red Light";
    if (colour == "yellow") return "Yellow Light";
    if (colour == "green") return "Green Light";
    if (colour == "blue") return "Blue Light";
    return "White Light";
}

// A sigcfg / sigscr name: letters, digits and '_' (others as their code).
[[nodiscard]] std::string type_name(const std::string& record, const std::string& flag) {
    std::string name = "ZDS_";
    const auto add = [&](const std::string& text) {
        for (const unsigned char c : text) {
            if (c < 0x80 && (std::isalnum(c) || c == '_')) {
                name += static_cast<char>(c);
            } else {
                char code[4];
                std::snprintf(code, sizeof code, "%02X", c);
                name += code;
            }
        }
    };
    add(record);
    if (!flag.empty()) {
        name += "_";
        add(flag);
    }
    return name;
}

// The converter's own logic for every type: the Russian automatic block
// (as Kuban_RTS's block head chooses its aspects): red while its block is
// not clear or the route not set; yellow before a red (or dark) signal;
// green before any other. RED is STOP_AND_PROCEED (the cab's КЖ), YELLOW
// APPROACH_1 (Ж), GREEN CLEAR_2 (З). Before a green the draw state is 4,
// ZDS's green_clear: on the four-aspect block (its flag 4) green alone,
// where its green before a yellow is yellow and green (ЖЗ).
[[nodiscard]] std::string block_script(const std::string& name) {
    return "SCRIPT " + name +
           "\r\n\r\n\textern float\tblock_state ();\r\n\textern float\troute_set ();\r\n\textern float\tnext_sig_lr ();\r\n"
           "\textern float\tdef_draw_state ();\r\n\textern float\tstate;\r\n\textern float\tdraw_state;\r\n\tfloat\t\tnext_state;\r\n\r\n"
           "\tnext_state = SIGASP_STOP;\r\n"
           "\tstate = SIGASP_STOP_AND_PROCEED;\r\n"
           "\tif (route_set () && (block_state () ==# BLOCK_CLEAR))\r\n\t{\r\n"
           "\t\tnext_state = next_sig_lr (SIGFN_NORMAL);\r\n"
           "\t\tif ((next_state ==# SIGASP_STOP) || (next_state ==# SIGASP_STOP_AND_PROCEED) || (next_state ==# SIGASP_RESTRICTING))\r\n"
           "\t\t{\r\n\t\t\tstate = SIGASP_APPROACH_1;\r\n\t\t}\r\n\t\telse\r\n\t\t{\r\n\t\t\tstate = SIGASP_CLEAR_2;\r\n\t\t}\r\n\t}\r\n"
           "\tdraw_state = def_draw_state (state);\r\n"
           "\tif ((state ==# SIGASP_CLEAR_2) && ((next_state ==# SIGASP_CLEAR_1) || (next_state ==# SIGASP_CLEAR_2)))\r\n"
           "\t{\r\n\t\tdraw_state = 4;\r\n\t}\r\n"
           "\tif ((state ==# SIGASP_CLEAR_2) && (next_state ==# SIGASP_APPROACH_2))\r\n"
           "\t{\r\n\t\tdraw_state = 7;\r\n\t}\r\n\r\n";
}

// A signal whose route goes off its track (a crossover: ZDS's main track
// itself bends over to the other one, its speed limit dropping, see
// diverging_signals): two yellows (APPROACH_2, the cab's Ж), the upper
// flashing while the next signal is open; red as the block signal's. The
// signal before it shows yellow flashing (block_script's 7).
[[nodiscard]] std::string diverging_script(const std::string& name) {
    return "SCRIPT " + name +
           "\r\n\r\n\textern float\tblock_state ();\r\n\textern float\troute_set ();\r\n\textern float\tnext_sig_lr ();\r\n"
           "\textern float\tdef_draw_state ();\r\n\textern float\tstate;\r\n\textern float\tdraw_state;\r\n\tfloat\t\tnext_state;\r\n\r\n"
           "\tnext_state = SIGASP_STOP;\r\n"
           "\tstate = SIGASP_STOP_AND_PROCEED;\r\n"
           "\tif (route_set () && (block_state () ==# BLOCK_CLEAR))\r\n\t{\r\n"
           "\t\tnext_state = next_sig_lr (SIGFN_NORMAL);\r\n"
           "\t\tstate = SIGASP_APPROACH_2;\r\n\t}\r\n"
           "\tdraw_state = def_draw_state (state);\r\n"
           "\tif ((state ==# SIGASP_APPROACH_2) && !((next_state ==# SIGASP_STOP) || (next_state ==# SIGASP_STOP_AND_PROCEED) || "
           "(next_state ==# SIGASP_RESTRICTING)))\r\n"
           "\t{\r\n\t\tdraw_state = 6;\r\n\t}\r\n\r\n";
}

// The home, exit and route signals whose block (to the next signal of
// their track, the way its trains run) holds a speed limit of 50 km/h or
// less below the one before the signal: their route goes over a crossover
// (ZDS's speeds: "Дарница_сьезд" 40; the track database has a curve there,
// no switch: the main track itself bends over). PROBABLE as ZDS's: the
// testers expect two yellows there.
[[nodiscard]] std::set<const formats::ZdsSignal*> diverging_signals(const formats::ZdsRoute& route) {
    std::set<const formats::ZdsSignal*> out;
    for (std::size_t t = 0; t < 2; ++t) {
        const auto n = static_cast<std::int64_t>(route.tracks[t].size());
        if (n == 0) continue;
        std::vector<double> limit(static_cast<std::size_t>(n), -1.0);
        for (const auto& speed : route.speeds[t]) {
            const auto lo = (std::max<std::int64_t>)((std::min)(speed.from, speed.to), 0);
            const auto hi = (std::min<std::int64_t>)((std::max)(speed.from, speed.to), n - 1);
            for (auto e = lo; e <= hi; ++e) limit[static_cast<std::size_t>(e)] = speed.kmh;
        }
        std::vector<const formats::ZdsSignal*> list;
        for (const auto& signal : route.signals[t]) list.push_back(&signal);
        // In the way the track's trains run: track 2's down the numbers.
        std::stable_sort(list.begin(), list.end(), [&](const auto* a, const auto* b) { return t == 0 ? a->element < b->element : a->element > b->element; });
        for (std::size_t k = 0; k < list.size(); ++k) {
            const auto& signal = *list[k];
            const auto type = lower(signal.type);
            if (type != "ab_entr" && type != "ab_exit" && type != "ab_rout") continue;
            const std::int64_t step = t == 0 ? 1 : -1;
            const std::int64_t end = k + 1 < list.size() ? list[k + 1]->element : (t == 0 ? n : -1);
            double lowest = -1.0;
            for (std::int64_t e = signal.element; e != end && e >= 0 && e < n; e += step) {
                const double v = limit[static_cast<std::size_t>(e)];
                if (v > 0.0 && (lowest < 0.0 || v < lowest)) lowest = v;
            }
            const std::int64_t before = signal.element - step;
            const double approach = before >= 0 && before < n ? limit[static_cast<std::size_t>(before)] : -1.0;
            if (lowest > 0.0 && lowest <= 50.0 && (approach < 0.0 || lowest < approach)) out.insert(&signal);
        }
    }
    return out;
}

[[nodiscard]] std::string number(double v) {
    if (std::abs(v) < 5e-5) v = 0.0; // no "-0"
    char text[32];
    std::snprintf(text, sizeof text, "%.4g", v);
    return text;
}

} // namespace

std::string signal_record(const formats::ZdsSignal& signal, const std::set<std::string>& records) {
    if (const auto model = lower(trim(signal.model)); !model.empty() && records.contains(model)) return model;
    const auto type = lower(signal.type);
    if (type == "ab_entr" || type == "ab_enter") return "signal_enter";
    if (type == "ab_exit" || type == "ab_rout" || type == "ab_route") return "signal_exit";
    if (signal.liter == "1" || signal.liter == "2") return "signal_pred";
    return "signal_line";
}

std::set<std::string> signal_records(const formats::ZdsRoute& route) {
    std::set<std::string> records{"signal_line", "signal_pred", "signal_enter", "signal_exit"};
    for (const auto& list : route.signals)
        for (const auto& signal : list)
            if (const auto model = lower(trim(signal.model)); !model.empty()) records.insert(model);
    return records;
}

fs::path signal_light_texture(const fs::path& rts_route) {
    const auto textures = find(rts_route, "TEXTURES");
    return textures.empty() ? fs::path{} : find(textures, "T_SignalLight.ace");
}

SignalSet zds_signal_set(const formats::ZdsRoute& route, const std::map<std::string, std::string>& shapes,
                         const std::map<std::string, fs::path>& configs, const fs::path& light_texture, std::vector<std::string>& notes) {
    SignalSet set;
    set.light_texture = light_texture;
    // RTS's Russian routes' glow (a small core in its square: Radius 0.49
    // for a lens), else MSTS's lens image (its own size).
    const std::string light_name = light_texture.empty() ? "siglight.ace" : "T_SignalLight.ace";
    const double light_radius = light_texture.empty() ? 0.12 : 0.49;
    // The records with a shape and a config.
    std::map<std::string, ZdsSignalConfig> parsed;
    for (const auto& [record, shape] : shapes) {
        const auto config = configs.find(record);
        if (config == configs.end()) continue;
        auto read_config = parse_zds_signal_config(read(config->second));
        if (read_config.lenses.empty()) continue;
        parsed.emplace(record, std::move(read_config));
        set.records.insert(record);
    }
    if (set.records.empty()) {
        set.error = "no signal model of ZDS's with its config";
        return set;
    }
    // A type a record and flag the route's signals use.
    std::string types, scripts;
    std::size_t type_count = 0;
    std::set<std::string> shapes_done;
    std::size_t left_out = 0;
    std::string shapes_list;
    std::size_t shape_count = 0;
    set.diverging = diverging_signals(route);
    for (const auto& list : route.signals) {
        for (const auto& signal : list) {
            const auto record = signal_record(signal, set.records);
            const bool diverging = set.diverging.contains(&signal);
            const auto key = record + "|" + signal.flag + (diverging ? "|D" : "");
            if (set.zds_styles.contains(key)) continue;
            const auto config = parsed.find(record);
            if (config == parsed.end()) {
                ++left_out;
                continue;
            }
            const auto name = type_name(record, signal.flag) + (diverging ? "_D" : "");
            // Its draw states: 0 red, 1 yellow, 2 green, 3 dark, 4 green
            // before a green, 5 two yellows, 6 two yellows the upper
            // flashing, 7 yellow flashing (before two yellows; the scripts'
            // numbers); its lights those lenses (with their colours) the
            // states light.
            std::vector<std::pair<std::string, std::string>> lights; // lens, colour
            std::array<std::vector<std::pair<std::size_t, bool>>, 8> states;
            const std::array<const char*, 8> aspects{"red", "yellow", "green", "off", "green_clear", "two_yellow", "two_yellow_flash", "yellow_flash"};
            for (std::size_t k = 0; k < aspects.size(); ++k) {
                for (const auto& light : aspect_lights(config->second, aspects[k], signal.flag)) {
                    const std::pair key_light{light.lens, light.colour};
                    auto it = std::find(lights.begin(), lights.end(), key_light);
                    if (it == lights.end()) it = lights.insert(lights.end(), key_light);
                    states[k].emplace_back(static_cast<std::size_t>(it - lights.begin()), light.flashing);
                }
            }
            types += "\tSignalType ( \"" + name + "\"\r\n\t\tSignalFnType ( NORMAL )\r\n\t\tSignalLightTex ( \"" + light_name + "\" )\r\n" +
                     "\t\tSigFlashDuration ( 0.5 0.5 )\r\n" + "\t\tSignalLights ( " + std::to_string(lights.size()) + "\r\n";
            for (std::size_t i = 0; i < lights.size(); ++i) {
                const auto& lens = config->second.lenses.at(lights[i].first);
                // RTS puts a light at the head's matrix less X and Z (turned
                // about the vertical); ZDS's model in MSTS's axes is (X, Z, Y).
                types += "\t\t\tSignalLight ( " + std::to_string(i) + " \"" + colour_name(lights[i].second) + "\"\r\n" + "\t\t\t\tPosition ( " +
                         number(-lens.x) + " " + number(lens.z) + " " + number(-lens.y) + " )\r\n" + "\t\t\t\tRadius ( " + number(light_radius * lens.size) +
                         " )\r\n\t\t\t)\r\n";
            }
            types += "\t\t)\r\n\t\tSignalDrawStates ( 8\r\n";
            const std::array<const char*, 8> state_names{"Red", "Yellow", "Green", "Dark", "GreenClear", "TwoYellow", "TwoYellowFlash", "YellowFlash"};
            for (std::size_t k = 0; k < states.size(); ++k) {
                types += "\t\t\tSignalDrawState ( " + std::to_string(k) + "\r\n\t\t\t\t\"" + state_names[k] + "\"\r\n";
                if (!states[k].empty()) {
                    types += "\t\t\t\tDrawLights ( " + std::to_string(states[k].size()) + "\r\n";
                    for (const auto& [light, flashing] : states[k])
                        types += "\t\t\t\t\tDrawLight ( " + std::to_string(light) + (flashing ? " SignalFlags ( FLASHING ) )\r\n" : " )\r\n");
                    types += "\t\t\t\t)\r\n";
                }
                types += "\t\t\t)\r\n";
            }
            types += "\t\t)\r\n\t\tSignalAspects ( 6\r\n"
                     "\t\t\tSignalAspect ( STOP \"Red\" SpeedKPH ( 0 ) )\r\n"
                     "\t\t\tSignalAspect ( STOP_AND_PROCEED \"Red\" SpeedKPH ( 0 ) )\r\n"
                     "\t\t\tSignalAspect ( RESTRICTING \"Red\" SpeedKPH ( 25 ) )\r\n"
                     "\t\t\tSignalAspect ( APPROACH_1 \"Yellow\" SpeedKPH ( 63 ) )\r\n"
                     "\t\t\tSignalAspect ( APPROACH_2 \"TwoYellow\" SpeedKPH ( 50 ) )\r\n"
                     "\t\t\tSignalAspect ( CLEAR_2 \"Green\" )\r\n"
                     "\t\t)\r\n\t\tSignalNumClearAhead ( 3 )\r\n\t)\r\n";
            ++type_count;
            scripts += diverging ? diverging_script(name) : block_script(name);
            const auto& shape = shapes.at(record);
            set.zds_styles.emplace(key, SignalStyle{.shape = shape,
                                                    .sub_objects = 1,
                                                    .heads = {{0, name}},
                                                    .side = 2.5,
                                                    .offset_x = config->second.offset_x,
                                                    .offset_y = config->second.offset_y,
                                                    .offset_z = config->second.offset_z,
                                                    .turn = config->second.turn});
            // The shape once, its head the whole model (its one matrix,
            // MAIN, the shape writer's), its type the first one met.
            if (shapes_done.insert(lower(shape)).second) {
                shapes_list += "\tSignalShape ( \"" + shape + "\"\r\n\t\t\"ZDS " + record + "\"\r\n\t\tSignalSubObjs ( 1\r\n" +
                               "\t\t\tSignalSubObj ( 0\r\n\t\t\t\t\"MAIN\" \"Head\"\r\n\t\t\t\tSigSubType ( SIGNAL_HEAD )\r\n\t\t\t\tSigSubSType ( \"" +
                               name + "\" )\r\n\t\t\t)\r\n\t\t)\r\n\t)\r\n";
                ++shape_count;
            }
        }
    }
    if (left_out > 0) notes.push_back(std::to_string(left_out) + " signals of a model with no config (left out)");
    // The scenery's other signals (the side tracks' and shunting ones: the
    // side tracks are not converted yet): their closed aspect ("red": red,
    // a shunting signal's blue by its config's red=@blue), an INFO head on
    // no track (no train sees it).
    for (const auto& [record, config] : parsed) {
        const auto name = type_name(record, "") + "_closed";
        std::vector<std::pair<std::string, std::string>> lights;
        for (const auto& light : aspect_lights(config, "red", "")) {
            const std::pair key_light{light.lens, light.colour};
            if (std::find(lights.begin(), lights.end(), key_light) == lights.end()) lights.push_back(key_light);
        }
        types += "\tSignalType ( \"" + name + "\"\r\n\t\tSignalFnType ( INFO )\r\n\t\tSignalLightTex ( \"" + light_name + "\" )\r\n" +
                 "\t\tSignalLights ( " + std::to_string(lights.size()) + "\r\n";
        for (std::size_t i = 0; i < lights.size(); ++i) {
            const auto& lens = config.lenses.at(lights[i].first);
            types += "\t\t\tSignalLight ( " + std::to_string(i) + " \"" + colour_name(lights[i].second) + "\"\r\n" + "\t\t\t\tPosition ( " +
                     number(-lens.x) + " " + number(lens.z) + " " + number(-lens.y) + " )\r\n" + "\t\t\t\tRadius ( " + number(light_radius * lens.size) +
                     " )\r\n\t\t\t)\r\n";
        }
        types += "\t\t)\r\n\t\tSignalDrawStates ( 1\r\n\t\t\tSignalDrawState ( 0\r\n\t\t\t\t\"Closed\"\r\n";
        if (!lights.empty()) {
            types += "\t\t\t\tDrawLights ( " + std::to_string(lights.size()) + "\r\n";
            for (std::size_t i = 0; i < lights.size(); ++i) types += "\t\t\t\t\tDrawLight ( " + std::to_string(i) + " )\r\n";
            types += "\t\t\t\t)\r\n";
        }
        types += "\t\t\t)\r\n\t\t)\r\n\t\tSignalAspects ( 1\r\n\t\t\tSignalAspect ( STOP \"Closed\" )\r\n\t\t)\r\n\t)\r\n";
        ++type_count;
        scripts += "SCRIPT " + name + "\r\n\r\n\textern float\tstate;\r\n\textern float\tdraw_state;\r\n\r\n\tstate = SIGASP_STOP;\r\n\tdraw_state = 0;\r\n\r\n";
        set.closed_types[record] = name;
        const auto& shape = shapes.at(record);
        if (shapes_done.insert(lower(shape)).second) {
            shapes_list += "\tSignalShape ( \"" + shape + "\"\r\n\t\t\"ZDS " + record + "\"\r\n\t\tSignalSubObjs ( 1\r\n" +
                           "\t\t\tSignalSubObj ( 0\r\n\t\t\t\t\"MAIN\" \"Head\"\r\n\t\t\t\tSigSubType ( SIGNAL_HEAD )\r\n\t\t\t\tSigSubSType ( \"" + name +
                           "\" )\r\n\t\t\t)\r\n\t\t)\r\n\t)\r\n";
            ++shape_count;
        }
    }
    // The lights' look: RTS's own (GLOBAL/TEXTURES/siglight.ace), the
    // colours as Kuban_RTS's.
    set.sigcfg = "SIMISA@@@@@@@@@@JINX0G0t______\r\n\r\n"
                 "_Skip ( \"openrts-zds-convert: ZDSimulator's signals, their lenses from its configs (data/global/signals)\" )\r\n\r\n"
                 "LightTextures ( 1\r\n\tLightTex ( \"" + light_name + "\" \"" + light_name + "\" 0 0 1 1 )\r\n)\r\n" +
                 "LightsTab ( 5\r\n"
                 "\tLightsTabEntry ( \"Red Light\" colour ( 255 255 20 28 ) )\r\n"
                 "\tLightsTabEntry ( \"Yellow Light\" colour ( 255 255 142 13 ) )\r\n"
                 "\tLightsTabEntry ( \"Green Light\" colour ( 255 0 255 130 ) )\r\n"
                 "\tLightsTabEntry ( \"White Light\" colour ( 255 255 243 200 ) )\r\n"
                 "\tLightsTabEntry ( \"Blue Light\" colour ( 255 31 117 254 ) )\r\n"
                 ")\r\n" +
                 std::string("SignalTypes ( ") + std::to_string(type_count) + "\r\n" + types + ")\r\n" + "SignalShapes ( " + std::to_string(shape_count) + "\r\n" +
                 shapes_list + ")\r\n" + "ScriptFiles ( 1\r\n\tScriptFile ( sigscr.dat )\r\n)\r\n";
    set.sigscr = "// openrts-zds-convert: the Russian automatic block for ZDSimulator's signals\r\n\r\n" + scripts;
    return set;
}

const SignalStyle* SignalSet::style_of(const formats::ZdsSignal& signal) const {
    if (zds()) {
        const auto it = zds_styles.find(signal_record(signal, records) + "|" + signal.flag + (diverging.contains(&signal) ? "|D" : ""));
        return it == zds_styles.end() ? nullptr : &it->second;
    }
    const auto type = lower(signal.type);
    const bool main = type == "ab_line" || type == "ab_entr" || type == "ab_enter" || type == "ab_exit" || type == "ab_rout" ||
                      type == "ab_route" || type == "pabline";
    const auto it = styles.find(main ? "main" : type == "ab_shnt" || type == "sh_sig" ? "shunting" : "");
    return it == styles.end() ? nullptr : &it->second;
}

SignalSet signal_set(const fs::path& rts_route) {
    SignalSet set{.from = rts_route};
    const auto config_file = find(rts_route, "sigcfg.dat");
    if (config_file.empty() || find(rts_route, "sigscr.dat").empty()) {
        set.error = utf8(rts_route) + " has no sigcfg.dat or sigscr.dat";
        return set;
    }
    const auto config = formats::parse_signal_config(read(config_file));
    if (!config.ok()) {
        set.error = utf8(config_file) + ": " + config.error;
        return set;
    }
    const auto shapes = find(rts_route, "SHAPES");
    for (const auto& [kind, style] : wanted_styles()) {
        if (!config.find_shape(style.shape) || shapes.empty() || find(shapes, style.shape).empty()) {
            set.error = utf8(rts_route) + " has no signal shape " + style.shape;
            return set;
        }
        for (const auto& [sub, type] : style.heads) {
            if (!config.find_type(type)) {
                set.error = utf8(rts_route) + "'s sigcfg.dat has no signal type " + type;
                return set;
            }
        }
        set.styles.emplace(kind, style);
    }
    return set;
}

fs::path default_signal_route(const fs::path& rts_root) {
    const auto routes = find(rts_root, "ROUTES");
    if (routes.empty()) return {};
    if (const auto kuban = find(routes, "Kuban_RTS"); !kuban.empty() && signal_set(kuban).ok()) return kuban;
    std::error_code error;
    std::vector<fs::path> found;
    for (const auto& entry : fs::directory_iterator(routes, error)) {
        if (entry.is_directory(error) && signal_set(entry.path()).ok()) found.push_back(entry.path());
    }
    std::sort(found.begin(), found.end());
    return found.empty() ? fs::path{} : found.front();
}

bool copy_signal_set(const SignalSet& set, const fs::path& route_folder, std::vector<std::string>& notes) {
    if (set.zds()) {
        bool ok = write_unicode(route_folder / "sigcfg.dat", set.sigcfg);
        if (!set.light_texture.empty()) ok = copy_file(set.light_texture, route_folder / "TEXTURES" / "T_SignalLight.ace", notes) && ok;
        std::ofstream out(route_folder / "sigscr.dat", std::ios::binary);
        note_written(route_folder / "sigscr.dat");
        out << set.sigscr;
        ok = static_cast<bool>(out) && ok;
        if (!ok) notes.push_back("signals: sigcfg.dat or sigscr.dat not written");
        return ok;
    }
    bool ok = copy_file(find(set.from, "sigcfg.dat"), route_folder / "sigcfg.dat", notes);
    ok = copy_file(find(set.from, "sigscr.dat"), route_folder / "sigscr.dat", notes) && ok;
    const auto shapes = find(set.from, "SHAPES");
    const auto textures = find(set.from, "TEXTURES");
    std::set<std::string> images;
    for (const auto& [kind, style] : set.styles) {
        const auto shape = find(shapes, style.shape);
        ok = copy_file(shape, route_folder / "SHAPES" / style.shape, notes) && ok;
        // Its shape description (.sd) when there is one.
        const auto stem = utf8(fs::path(style.shape).stem());
        if (const auto sd = find(shapes, stem + ".sd"); !sd.empty()) ok = copy_file(sd, route_folder / "SHAPES" / (stem + ".sd"), notes) && ok;
        if (const auto body = formats::load_binary_shape_body(shape); body.ok()) {
            for (const auto& image : formats::extract_image_filenames_from_binary_shape(*body.body).filenames) images.insert(lower(utf8(image.filename())));
        } else {
            notes.push_back("signals: " + style.shape + "'s images not read");
        }
    }
    // The lights' textures (sigcfg's LightTextures).
    const auto config = formats::parse_signal_config(read(find(set.from, "sigcfg.dat")));
    for (const auto& texture : config.light_textures) images.insert(lower(texture.file));
    if (textures.empty()) {
        notes.push_back("signals: " + utf8(set.from) + " has no TEXTURES");
        return false;
    }
    std::error_code error;
    for (const auto& image : images) {
        // The image and its seasons' and night's copies in TEXTURES' folders.
        if (const auto file = find(textures, image); !file.empty()) {
            ok = copy_file(file, route_folder / "TEXTURES" / file.filename(), notes) && ok;
        } else {
            notes.push_back("signals: no " + image + " in " + utf8(textures));
        }
        for (const auto& entry : fs::directory_iterator(textures, error)) {
            if (!entry.is_directory(error)) continue;
            if (const auto file = find(entry.path(), image); !file.empty())
                ok = copy_file(file, route_folder / "TEXTURES" / entry.path().filename() / file.filename(), notes) && ok;
        }
    }
    return ok;
}

} // namespace openrts::zds
