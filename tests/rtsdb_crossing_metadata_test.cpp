#include <openrts/formats/route_database.hpp>

#include <cstdio>
#include <string>

int main() {
    using namespace openrts::formats;
    RouteDatabase source;
    source.crossing_settings = {
        {101u, "Station throat", 0u},
        {102u, "Station throat", 0u},
        {203u, "North line", 1u},
    };

    std::string error;
    const auto bytes = write_route_database({}, source, error);
    if (bytes.empty()) {
        std::fprintf(stderr, "FAIL: write crossing metadata: %s\n", error.c_str());
        return 1;
    }
    const auto restored = parse_route_database(bytes);
    if (!restored.ok()) {
        std::fprintf(stderr, "FAIL: parse saved RTSDB: %s\n", restored.error.c_str());
        return 1;
    }
    if (restored.crossing_settings.size() != 3 ||
        restored.crossing_settings[0].uid != 101u ||
        restored.crossing_settings[1].uid != 102u ||
        restored.crossing_settings[0].group != restored.crossing_settings[1].group ||
        restored.crossing_settings[0].kind != 0u ||
        restored.crossing_settings[2].uid != 203u ||
        restored.crossing_settings[2].kind != 1u) {
        std::fprintf(stderr, "FAIL: crossing grouping or station/line classification changed on RTSDB round-trip\n");
        return 1;
    }
    return 0;
}
