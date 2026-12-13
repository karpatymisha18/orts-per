#include <cstdlib>
#include <iostream>
#include <string>

#include <openrts/formats/route_database.hpp>
#include <openrts/formats/track_database.hpp>

namespace {

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

openrts::formats::TrackItem signal(const float x) {
    openrts::formats::TrackItem item;
    item.kind = openrts::formats::TrackItemKind::signal;
    item.has_position = true;
    item.tile_x = -4855;
    item.tile_z = 14866;
    item.x = x;
    item.y = -47.8597f;
    item.z = -448.8088f;
    return item;
}

} // namespace

int main() {
    using namespace openrts::formats;

    TrackDatabase tdb;
    tdb.items = {signal(-646.7348f), signal(-646.7348f), signal(-646.7348f)};

    RouteDatabase route;
    RouteSignalUnit unit;
    unit.position = {.tile_x = -4855, .tile_z = 14866, .x = -646.7348, .y = -47.8597, .z = -448.8088};
    unit.items = 2;
    unit.name = "Ч1";
    route.signal_units.push_back(unit);

    const auto matched = match_signal_units(tdb, route);
    check(matched.size() == 2, "one RTS signal unit matches NumSigItems=2 TDB items");
    check(matched.contains(0) && matched.contains(1), "both exact-position signal items are matched");
    check(!matched.contains(2), "the unit does not consume more items than NumSigItems");

    // A moved signal still uses the remaining capacity, but not more than
    // NumSigItems across exact and nearest matches.
    TrackDatabase moved_tdb;
    moved_tdb.items = {signal(-646.7348f), signal(-636.7348f), signal(-626.7348f)};
    const auto moved = match_signal_units(moved_tdb, route);
    check(moved.size() == 2, "nearest fallback fills only the remaining NumSigItems capacity");
    check(moved.contains(0) && moved.contains(1), "one exact and one shifted signal use the two available slots");

    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
