// ZDSimulator route files (formats/zds_route) and the converter's layout of
// them (tools/zds-convert): a small made-up route written here (no ZDS
// content in the repository).

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <glm/geometric.hpp>

#include <openrts/formats/zds_route.hpp>

#include "../tools/zds-convert/src/layout.hpp"

namespace {

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

void write(const std::filesystem::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary);
    out << text;
}

// 30 elements of 100 m along y; track 1 at x 3.75, track 2 at -3.75.
std::string track(const double x) {
    std::string out;
    char line[160];
    for (int i = 0; i < 30; ++i) {
        std::snprintf(line, sizeof line, "%.2f,%d,0,%.2f,%d,0,%d,%d,%s,3,%d;\n", x, i * 100, x, (i + 1) * 100, i == 0 ? -1 : i, i == 29 ? -2 : i + 2,
                      i == 9 ? "m:" : "0", 100000 + i * 100);
        out += line;
    }
    return out;
}

} // namespace

int main() {
    namespace fs = std::filesystem;
    const auto folder = fs::temp_directory_path() / "openrts_zds_route_test" / "Test-Route";
    std::error_code ec;
    fs::remove_all(folder.parent_path(), ec);
    fs::create_directories(folder);
    write(folder / "route1.trk", track(3.75));
    write(folder / "route2.trk", track(-3.75));
    // A side track off track 1 to the right from element 10 to element 20,
    // its exit Н3; a second one that never comes back (a warning).
    write(folder / "branch_tracks1.dat", "; станция А, 3 путь\n10\t7.5\n20\t0\tН3\nsh_sig\t15\t0\tМ7\n");
    write(folder / "branch_tracks2.dat", "; съезд\n21\t-7.47\n12\t0\n");
    // 28: no flag, a model (two tabs: the flag's empty field).
    write(folder / "svetofor1.dat", "5\tab_entr\tН\t4\n15\tab_exit\tН1\t4\tsignal_exit2x2\n25\tab_enter\tX\n28\tab_entr\tЧ\t\tsignal_enterN\n99\tab_line\t1\n");
    write(folder / "speeds1.dat", "1\t30\t80\n");
    // Track 2: from the higher number, a note, an end past the route.
    write(folder / "speeds2.dat", "40\t10\t70\tСтанция А\n");
    write(folder / "start_kilometers_Russian.dat", "Станция А 12 11\n");
    // An older route's file in cp1251: "Аб" (0xC0 0xE1).
    write(folder / "start_kilometers.dat", std::string("\xC0\xE1 3 2\n"));
    // The electric trains' list: the station again and a stopping point
    // before it (only there).
    write(folder / "start_kilometers_EMU_Russian.dat", "з.п.Платформа_5_км 6 5\nСтанция А 12 11\n");

    const auto route = openrts::formats::load_zds_route(folder, "Russian");
    check(route.ok(), "the route reads: " + route.error);
    check(route.tracks[0].size() == 30 && route.tracks[1].size() == 30, "30 elements a track");
    check(route.tracks[0][9].command == "m:" && route.tracks[0][9].voltage == 3 && route.tracks[0][9].ordinate == 100900, "an element's columns");
    check(route.branches[0].size() == 1 && route.branches[0][0].points.size() == 2, "one side track off track 1");
    if (!route.branches[0].empty() && route.branches[0][0].points.size() == 2) {
        const auto& b = route.branches[0][0];
        check(b.comment == "станция А, 3 путь", "the side track's note: " + b.comment);
        check(b.points[0].element == 9 && std::abs(b.points[0].offset - 7.5) < 1e-9, "it leaves at element 10, 7.5 m");
        check(b.points[1].element == 19 && b.points[1].offset == 0.0 && b.points[1].signal == "Н3", "it comes back at element 20 with Н3");
    }
    check(route.signals[0].size() == 4, "four signals on track 1 (one out of range skipped)");
    if (route.signals[0].size() == 4) {
        check(route.signals[0][3].flag.empty() && route.signals[0][3].model == "signal_enterN", "an empty flag keeps the model in its column");
        check(route.signals[0][1].model == "signal_exit2x2" && route.signals[0][1].liter == "Н1", "an exit signal's liter and model");
        check(route.signals[0][2].type == "ab_entr", "ab_enter read as ab_entr: " + route.signals[0][2].type);
    }
    check(route.speeds[0].size() == 1 && route.speeds[0][0].from == 0 && route.speeds[0][0].to == 29 && route.speeds[0][0].kmh == 80.0, "a speed limit");
    check(route.speeds[1].size() == 1 && route.speeds[1][0].from == 29 && route.speeds[1][0].to == 9 && route.speeds[1][0].note == "Станция А",
          "track 2's limit from the higher number, cut to the route, its note");
    check(!route.branches[0].empty() && route.branches[0][0].shunting.size() == 1 && route.branches[0][0].shunting[0].element == 14 &&
              route.branches[0][0].shunting[0].liter == "М7",
          "a side track's shunting signal (sh_sig)");
    check(route.stations.size() == 2 && route.stations[1].name == "Станция А" && route.stations[1].forward == 11 && route.stations[1].backward == 10 &&
              !route.stations[1].stop,
          "the Russian station list, a name with a space");
    check(route.stations.size() == 2 && route.stations[0].name == "з.п.Платформа_5_км" && route.stations[0].forward == 5 && route.stations[0].stop,
          "a stopping point from the EMU list, in its place before the station");
    check(openrts::formats::zds_text("\xC0\xE1") == "Аб", "cp1251 text as UTF-8");
    check(openrts::formats::zds_text("Аб") == "Аб", "UTF-8 text as it is");

    // The layout: the side track 7.5 m to the right (+x) of track 1 between
    // its two changes, on track 1 at both ends.
    const auto layout = openrts::zds::lay_out(route);
    check(layout.branches.size() == 2, "two side tracks laid out");
    if (!layout.branches.empty()) {
        const auto& b = layout.branches.front();
        check(!b.points.empty() && std::abs(b.points.front().x - 3.75) < 0.01 && std::abs(b.points.front().y - 900.0) < 0.01, "it starts on track 1 at 900 m");
        check(!b.points.empty() && std::abs(b.points.back().x - 3.75) < 0.01 && std::abs(b.points.back().y - 2000.0) < 0.01, "it ends on track 1 at 2000 m");
        bool parallel = false;
        for (const auto& p : b.points) parallel = parallel || (std::abs(p.y - 1500.0) < 5.0 && std::abs(p.x - 11.25) < 0.01);
        check(parallel, "7.5 m to the right in between");
        check(!b.over_other_main, "not over the other main track");
        bool shunting = false;
        for (const auto& sig : layout.signals) shunting = shunting || (sig.liter == "М7" && std::abs(sig.at.x - 13.25) < 0.6 && std::abs(sig.at.y - 1400.0) < 11.0);
        check(shunting, "М7 on the side track by element 15");
    }
    if (layout.branches.size() == 2) {
        // Track 2's side track: its trains run towards lower y, so -7.47 is
        // towards +x (track 1), from element 21's end (2100 m).
        const auto& b = layout.branches[1];
        check(b.over_other_main, "-7.47: over the other main track");
        check(!b.points.empty() && std::abs(b.points.front().y - 2100.0) < 0.01, "track 2's side track starts at element 21's end");
        bool on_track1 = false;
        for (const auto& p : b.points) on_track1 = on_track1 || (std::abs(p.y - 1600.0) < 5.0 && std::abs(p.x - 3.72) < 0.02);
        check(on_track1, "it runs on track 1 in between");
    }
    // The stopping points no list has: where the scenarios' trains stop
    // (their [timetable]s), the Russian folder's; passing points, block
    // posts and the listed stations' own lines left out; one place of two
    // scenarios (о.п. Береговая, Береговая) and of both tracks one point.
    {
        const auto other = folder.parent_path() / "Test-Timetable";
        fs::create_directories(other / "scenaries" / "Russian");
        fs::create_directories(other / "scenaries" / "English");
        write(other / "route1.trk", track(3.75));
        write(other / "route2.trk", track(-3.75));
        write(other / "start_kilometers_Russian.dat", "Начало 1 1\nКонец 30 30\n");
        write(other / "scenaries" / "Russian" / "1.sc1",
              "[common]\nname=1\n[timetable]\n1\tНачало\t08.00\t08.05\n10\tПлатформа 1 км\t08.10\t08.11\n20\tо.п. Береговая\t08.20\t08.21\n"
              "24\tБл.п. 2 км\t08.25\t08.26\n26\tПроезд\t08.30\t08.30\n30\tКонец\t08.40\t\n[end]\n");
        write(other / "scenaries" / "Russian" / "2.sc2", "[timetable]\n30\tКонец\t09.00\t09.05\n21\tБереговая\t09.10\t09.11\n11\tПлатформа 1км\t09.20\t09.21\n");
        write(other / "scenaries" / "Russian" / "3.sc1", "[timetable]\n21\tБереговая\t10.00\t10.01\n");
        write(other / "scenaries" / "English" / "1.sc1", "[timetable]\n15\tBeregovaya\t08.20\t08.21\n");
        const auto timetable = openrts::formats::load_zds_route(other, "Russian");
        check(timetable.ok(), "the timetable route reads: " + timetable.error);
        std::string names;
        for (const auto& s : timetable.stations) names += s.name + " " + std::to_string(s.forward) + "/" + std::to_string(s.backward) + "; ";
        check(timetable.stations.size() == 4, "two stations and two stopping points from the timetables: " + names);
        if (timetable.stations.size() == 4) {
            const auto& first = timetable.stations[1];
            const auto& second = timetable.stations[2];
            check(first.name == "Платформа 1 км" && first.forward == 9 && first.backward == 10 && first.stop && first.timetable,
                  "a stopping point of both tracks' timetables: " + names);
            check(second.name == "Береговая" && second.forward == 20 && second.backward == 20 && second.stop && second.timetable,
                  "two scenarios' point at their middle, the name without о.п.: " + names);
            check(!timetable.stations[0].timetable && !timetable.stations[3].timetable, "the listed stations stay as listed");
        }
    }
    fs::remove_all(folder.parent_path(), ec);
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "zds route: all checks passed\n";
    return 0;
}
