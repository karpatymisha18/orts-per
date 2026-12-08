#include <openrts/simulation/auto_mode.hpp>

#include <algorithm>

#include <openrts/simulation/distributor.hpp>

namespace openrts::simulation {

namespace {

constexpr float atm_per_mpa = 1.0f / 0.0980665f; // the model's atm are kgf/cm²
constexpr float tare_per_axle = 6500.0f;         // kg
constexpr float gross_per_axle = 23500.0f;       // kg
// The relay's valves: open the wider the further the ТЦ is from its target
// (1/s: it follows within a fraction of a second) and at most this fast
// (atm/s, well ahead of the 483 filling its control line, so the ТЦ fills
// in the 483's time). At the target both are shut: lap. A band to stand in
// lap within (0.02 atm, as the 483's own) left the ТЦ that much short of
// it, and as much in a released car.
constexpr float relay_gain = 8.0f;
constexpr float relay_rate = 1.0f;

float axles_of(const formats::WagonDefinition& wagon) noexcept {
    const int wheels = wagon.wheels;
    if (wheels >= 8) return static_cast<float>(wheels) / 2.0f;
    if (wheels >= 2) return static_cast<float>(wheels);
    return 4.0f;
}

} // namespace

AutoModeMasses auto_mode_masses(const formats::WagonDefinition& wagon) noexcept {
    const float mass = (std::max)(wagon.mass, 1.0f);
    const float axles = axles_of(wagon);
    const auto& brakes = wagon.brakes;
    AutoModeMasses out;
    out.tare = brakes.empty_mass > 0.0f ? brakes.empty_mass : (std::min)(mass, tare_per_axle * axles);
    out.gross = brakes.freight_full_mass > 0.0f ? out.tare + brakes.freight_full_mass : (std::max)(gross_per_axle * axles, mass);
    // Not a car that carries nothing: a tonne at least between the two.
    out.gross = (std::max)(out.gross, out.tare + 1000.0f);
    return out;
}

float auto_mode_load(const float mass, const AutoModeMasses& masses) noexcept {
    const float span = masses.gross - masses.tare;
    if (span <= 0.0f) return mass > masses.tare ? 1.0f : 0.0f;
    return std::clamp((mass - masses.tare) / span, 0.0f, 1.0f);
}

float auto_mode_full_cylinder(const float u, const float tare) noexcept {
    // Empty: 732-ЦВ-ЦЛ's table 10 by the tare, the middle of each range
    // (0.135 the nominal of 0.12-0.16 up to 27 t).
    const float empty = (tare <= 27000.0f ? 0.135f : tare <= 32000.0f ? 0.16f : tare <= 36000.0f ? 0.19f : 0.22f) * atm_per_mpa;
    const float half = 0.29f * atm_per_mpa; // 50 %, a calibration point
    const float full = auto_mode_control_full; // 0.32 MPa from 60 %
    const float x = std::clamp(u, 0.0f, 1.0f);
    if (x >= 0.6f) return full;
    if (x >= 0.5f) return half + (full - half) * (x - 0.5f) / 0.1f;
    return empty + (half - empty) * x / 0.5f;
}

bool auto_mode_fitted(const formats::WagonDefinition& wagon) noexcept {
    if (wagon.kind != formats::WagonKind::freight || !(wagon.brakes.system & 5)) return false;
    if (distributor_kind(wagon) != DistributorKind::vr483) return false;
    // A distributor of its own in Luau, no built-in one named over it.
    return wagon.brakes.distributor_script.empty() || wagon.brakes.distributor != formats::BrakeDistributor::inferred;
}

float auto_mode_force_pressure(const formats::WagonDefinition& wagon) noexcept {
    const float pressure = wagon.brakes.cylinder_pressure_for_max_force;
    if (wagon.brakes.realistic_brake_force > 0.0f) return pressure;
    const auto masses = auto_mode_masses(wagon);
    return pressure * auto_mode_full_cylinder(auto_mode_load(wagon.mass, masses), masses.tare) /
           distributor_full_cylinder(DistributorKind::vr483, DistributorLoad::loaded);
}

float step_auto_mode_damper(const float set, const float load, const float h) noexcept {
    if (set < 0.0f) return load;
    // Its piston at a steady pace through the orifice: no overshoot, the
    // whole travel in auto_mode_damper_seconds.
    const float most = h / auto_mode_damper_seconds;
    return set + std::clamp(load - set, -most, most);
}

float auto_mode_target(const float control, const float full) noexcept {
    return std::clamp(control, 0.0f, auto_mode_control_full) * full / auto_mode_control_full;
}

void step_auto_mode_relay(float& cylinder, float& auxiliary, const float target, const float auxiliary_volume, const float cylinder_volume,
                          const float h) noexcept {
    const float goal = (std::max)(target, 0.0f);
    const float open = (std::min)(relay_gain * h, 1.0f);
    if (cylinder < goal && auxiliary > cylinder) {
        // Fill from the ЗР, at most till the two stand equal.
        const float share = cylinder_volume / (std::max)(auxiliary_volume, 1e-6f);
        const float rise = (std::min)((std::min)((goal - cylinder) * open, relay_rate * h), (auxiliary - cylinder) / (1.0f + share));
        cylinder += rise;
        auxiliary = (std::max)(auxiliary - rise * share, 0.0f);
    } else if (cylinder > goal) {
        // Let out to the atmosphere.
        cylinder = (std::max)(cylinder - (std::min)((cylinder - goal) * open, relay_rate * h), goal);
    }
}

} // namespace openrts::simulation
