#pragma once

// The station routes moved to simulation (2026-12-04: the КЛУБ's electronic
// map takes its ways from them too); the server's names for them.
#include <openrts/simulation/station_routes.hpp>

namespace openrts::server {

using simulation::StationRoutes;
namespace route_flag = simulation::route_flag;
namespace point_flag = simulation::point_flag;

} // namespace openrts::server
