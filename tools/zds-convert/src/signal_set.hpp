#pragma once

// The signals of a converted route, either way:
// - ZDS's own signal models (the objects.ref records svetofor*.dat names,
//   else the type's default), lit as their configs say (<record>.ini beside
//   the model or in data/global/signals: lenses, the aspects' lenses, the
//   flag's variants, an offset), with a sigcfg.dat and sigscr.dat of the
//   converter's own: a type a record and flag, every one a Russian
//   automatic block signal (red, yellow before a red, green);
// - else an installed RTS route's signal set (Kuban_RTS's block head)
//   copied in.
// The aspects give the cab signal's codes and the КЛУБ's (SIGASP: К, КЖ,
// Ж, З).

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <openrts/formats/zds_route.hpp>

namespace openrts::zds {

// A signal as placed: its shape, the sub-objects shown, the heads (a
// SignalUnit each: the sub-object and its sigcfg type), where it stands.
struct SignalStyle {
    std::string shape;             // x.s
    std::uint32_t sub_objects{};   // SignalSubObj
    std::vector<std::pair<std::uint32_t, std::string>> heads;
    double side{};                 // m to the right of the track
    // The config's offset (ZDS: X right, Y along the way its trains run, Z
    // up; the turn in radians, clockwise).
    double offset_x{}, offset_y{}, offset_z{}, turn{};
};

struct SignalSet {
    std::filesystem::path from; // an RTS route's set (Kuban_RTS), when that
    // By ZDS's kind of signal: "main", "shunting" (an RTS route's set).
    std::map<std::string, SignalStyle> styles;
    // ZDS's own: by "<record>|<flag>"; the files written into the route.
    std::map<std::string, SignalStyle> zds_styles;
    std::set<std::string> records; // the records it has (a shape and a config each)
    // Its signals of a route over a crossover: their kind of two yellows
    // (signal_set.cpp's diverging_signals), by the route's own signals.
    std::set<const formats::ZdsSignal*> diverging;
    // The scenery's signal models (the records, lower case) lit closed:
    // their type (an INFO head on no track).
    std::map<std::string, std::string> closed_types;
    std::filesystem::path light_texture; // copied into TEXTURES
    std::string sigcfg, sigscr;
    std::string error;
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
    [[nodiscard]] bool zds() const noexcept { return !zds_styles.empty(); }
    // The style of a svetofor*.dat signal; nullptr: none.
    [[nodiscard]] const SignalStyle* style_of(const formats::ZdsSignal& signal) const;
};

// The objects.ref record ZDS draws a svetofor signal with: its model column
// when that names one of `records` (lower case), else the type's: ab_line
// signal_line (signal_pred for the liters 1 and 2: the distant signal),
// ab_entr signal_enter, ab_exit and ab_rout signal_exit (ZDS's docs,
// routes/signals); pabline as ab_line. Lower case.
[[nodiscard]] std::string signal_record(const formats::ZdsSignal& signal, const std::set<std::string>& records);
// The records the route's signals may be drawn with (their model columns
// and the defaults), for the scenery to convert.
[[nodiscard]] std::set<std::string> signal_records(const formats::ZdsRoute& route);

// ZDS's own signals: `shapes` and `configs` by record (the scenery's
// type_shapes / type_configs). A signal whose record has no shape or no
// config is drawn with its type's default; none: left out (notes). The
// lights' glow: `light_texture` (an RTS route's T_SignalLight.ace, copied
// in), else GLOBAL's siglight.ace (a lens's size).
[[nodiscard]] SignalSet zds_signal_set(const formats::ZdsRoute& route, const std::map<std::string, std::string>& shapes,
                                       const std::map<std::string, std::filesystem::path>& configs, const std::filesystem::path& light_texture,
                                       std::vector<std::string>& notes);
// An installed RTS route's T_SignalLight.ace (its TEXTURES); empty: none.
[[nodiscard]] std::filesystem::path signal_light_texture(const std::filesystem::path& rts_route);

// The set of `rts_route` (an installed RTS route folder with sigcfg.dat and
// sigscr.dat) when it has the types and shapes the converter uses (those of
// Kuban_RTS); else its error says what it lacks.
[[nodiscard]] SignalSet signal_set(const std::filesystem::path& rts_route);

// The route among `rts_root`'s ROUTES the converter takes its signals from
// when ZDS's own cannot be made (no scenery): Kuban_RTS, else the first
// with the set; empty: none.
[[nodiscard]] std::filesystem::path default_signal_route(const std::filesystem::path& rts_root);

// The set into `route_folder`: ZDS's sigcfg.dat and sigscr.dat written;
// an RTS route's copied with its shapes (.s, .sd), their images and the
// lights' textures.
bool copy_signal_set(const SignalSet& set, const std::filesystem::path& route_folder, std::vector<std::string>& notes);

} // namespace openrts::zds
