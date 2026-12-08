#pragma once

#include <openrts/formats/rolling_stock.hpp>

// The freight cars' auto mode (авторежим) 265А-1 under the realistic air
// (docs/train.md, "Freight auto mode"; TrainSettings::freight_auto_mode, a
// brake setting, off by default): a regulator between a freight car's ВР 483
// and its brake cylinder. The 483 stands on its medium mode (composite
// shoes, which the setting gives every freight car) and fills the АР's
// control line; the АР's relay fills the ТЦ from the ЗР to a pressure by the
// car's load, holds it in lap (filling a leak again while the 483 brakes)
// and lets it out as the 483 releases, steps of the mountain mode too. Not a
// factor on the 483's pressure: the relay's own valve with the ТЦ's
// pressure as its feedback.
//
// The figures (testers' specification of 2026-12-03 after 732-ЦВ-ЦЛ, 2023,
// and Асадченко, 2006, § 6.2): the ТЦ at full service by the load
// u = (mass - tare) / (gross - tare): 0.135 MPa empty (0.12-0.16, tare up
// to 27 t; 27-32 t 0.15-0.17, 32-36 t 0.18-0.20, 36-45 t 0.21-0.23),
// 0.29 MPa at 50 % (a calibration point), 0.32 MPa from 60 % (0.30-0.34
// with the 483's 295М chamber, whose medium mode the control line gets).
// The damper moves the relay's setting from empty to loaded in 30 s
// (20-40 s, a 0.4 mm orifice): a change of the load reaches the ТЦ slowly,
// not the cylinder's filling. The spring's first jump of the ТЦ is not
// modelled (no figure in the sources).
namespace openrts::simulation {

// A car's tare and its gross mass, kg: Open Rails's WagonEmptyWeight (the
// tare) and FreightWeightWhenFull (tare + it the gross) when its file gives
// them; else the tare is its mass, at most 6.5 t an axle, and the gross
// 23.5 t an axle or its mass if heavier (RTS content has an empty car and
// a loaded one each a file of its own: the empty one's mass is its tare,
// the loaded one's its gross). Axles: NumWheels / 2 from 8 wheels (a
// four-axle car's 8), NumWheels below that (files that count the axles: a
// 95 t car with 4), 4 without it.
struct AutoModeMasses {
    float tare{};
    float gross{};
};
[[nodiscard]] AutoModeMasses auto_mode_masses(const formats::WagonDefinition& wagon) noexcept;

// The load u, 0..1.
[[nodiscard]] float auto_mode_load(float mass, const AutoModeMasses& masses) noexcept;

// The ТЦ at full service with the load `u` set (atm; the table above, linear
// between its points; empty by the tare, kg).
[[nodiscard]] float auto_mode_full_cylinder(float u, float tare) noexcept;

// The 483's medium mode with the 295М chamber: its control line at full
// service, atm (kgf/cm², 0.32 MPa); the relay passes it whole to a loaded
// car's ТЦ.
inline constexpr float auto_mode_control_full = 0.32f / 0.0980665f;
// The control line's volume (the relay's lower piston), m³.
inline constexpr float auto_mode_control_volume = 0.0015f;
// The damper's full travel, s.
inline constexpr float auto_mode_damper_seconds = 30.0f;

// Whether the setting gives a car the auto mode: a freight car with the
// built-in ВР 483 (not one in Luau) and air brakes.
[[nodiscard]] bool auto_mode_fitted(const formats::WagonDefinition& wagon) noexcept;

// The ТЦ pressure at which an auto mode car's content brake force applies
// (distributor.hpp, brake_force_pressure): ORTSBrakeForce's
// BrakeCylinderPressureForMaxBrakeBrakeForce, else the full service ТЦ of
// the load its file's mass gives, as the content means its MaxBrakeForce.
[[nodiscard]] float auto_mode_force_pressure(const formats::WagonDefinition& wagon) noexcept;

// The damper: the load the relay is set to (`set`, < 0: none yet, the load
// at once) towards `load`, a full travel in auto_mode_damper_seconds.
[[nodiscard]] float step_auto_mode_damper(float set, float load, float h) noexcept;

// The relay's target: `full` (auto_mode_full_cylinder) as the control line
// stands to its full service.
[[nodiscard]] float auto_mode_target(float control, float full) noexcept;

// One sub-step of `h` s of the relay: the ТЦ (`cylinder`, atm) towards
// `target`, filled from the ЗР (`auxiliary`, its air taken as the volumes
// give, m³) while it is higher, or let out, its valves open the wider the
// further it is (1 atm/s at most); at the target, lap: a leak is filled
// again as it goes.
void step_auto_mode_relay(float& cylinder, float& auxiliary, float target, float auxiliary_volume, float cylinder_volume,
                          float h) noexcept;

} // namespace openrts::simulation
