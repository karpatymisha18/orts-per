// Brake distributors (simulation/distributor.hpp, docs/scripting.md): the
// built-in ones on the test stand behave as a ВР should; the Luau copy of
// the 292 (sdk/luau/vr292.luau) gives what the built-in one gives; Luau's
// sandbox, time limit and errors.
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

#include <openrts/formats/rolling_stock.hpp>
#include <openrts/script/luau.hpp>
#include <openrts/simulation/auto_mode.hpp>
#include <openrts/simulation/distributor.hpp>

#ifndef OPENRTS_SOURCE_DIR
#define OPENRTS_SOURCE_DIR "."
#endif

namespace {

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }
}

std::string read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

openrts::simulation::DistributorCar car_of(const openrts::simulation::DistributorKind kind) {
    openrts::simulation::DistributorCar car;
    car.kind = kind;
    car.auxiliary_volume = openrts::simulation::distributor_auxiliary_volume(kind);
    car.mass = 70000.0f;
    car.full_cylinder = 3.8f;
    return car;
}

// The freight cars' auto mode 265А-1 (simulation/auto_mode.hpp), after the
// testers' specification of 2026-12-03: the ТЦ at full service by the load,
// the masses, the damper, and the relay behind a ВР 483 on its medium mode
// with the pipe held to a program (lap with a leak, release, the mountain
// mode's steps, a jump of the load).
void auto_mode_checks() {
    using namespace openrts::simulation;
    constexpr float mpa = 0.0980665f; // a kgf/cm² in MPa
    const auto in_mpa = [&](const float atm) { return atm * mpa; };
    const auto text = [](const float value) { return std::to_string(value); };

    // 1-3: the ТЦ at full service by the load.
    check(std::abs(in_mpa(auto_mode_full_cylinder(0.0f, 24000.0f)) - 0.135f) < 0.001f, "auto mode: empty, 0.135 MPa");
    check(std::abs(in_mpa(auto_mode_full_cylinder(1.0f, 24000.0f)) - 0.32f) < 0.001f, "auto mode: loaded, 0.32 MPa");
    check(std::abs(in_mpa(auto_mode_full_cylinder(0.5f, 24000.0f)) - 0.29f) < 0.001f, "auto mode: half, 0.29 MPa");
    check(std::abs(in_mpa(auto_mode_full_cylinder(0.6f, 24000.0f)) - 0.32f) < 0.001f, "auto mode: 60 %, the plateau's 0.32 MPa");
    check(std::abs(auto_mode_control_full * mpa - 0.32f) < 1e-4f, "auto mode: the 483's medium mode gives its line 0.32 MPa");
    float last = 0.0f;
    bool rising = true;
    for (int k = 0; k <= 100; ++k) {
        const float p = auto_mode_full_cylinder(static_cast<float>(k) / 100.0f, 24000.0f);
        rising = rising && p >= last - 1e-6f;
        last = p;
    }
    check(rising, "auto mode: the ТЦ never falls as the load grows");
    // The empty car's by its tare (732-ЦВ-ЦЛ, table 10).
    check(std::abs(in_mpa(auto_mode_full_cylinder(0.0f, 30000.0f)) - 0.16f) < 0.001f, "auto mode: tare 27-32 t, 0.15-0.17 MPa");
    check(std::abs(in_mpa(auto_mode_full_cylinder(0.0f, 34000.0f)) - 0.19f) < 0.001f, "auto mode: tare 32-36 t, 0.18-0.20 MPa");
    check(std::abs(in_mpa(auto_mode_full_cylinder(0.0f, 40000.0f)) - 0.22f) < 0.001f, "auto mode: tare 36-45 t, 0.21-0.23 MPa");

    // The masses: Open Rails's keys, else by the axles; the load is the
    // freight's share of what the car carries, not the mass over the gross.
    const auto wagon = [](const std::string& body) {
        return openrts::formats::parse_wagon("Wagon ( w\n Type ( Freight )\n Size ( 3m 4m 14m )\n BrakeSystemType ( \"Air_single_pipe\" )\n" + body +
                                             ")");
    };
    const auto keyed = wagon(" Mass ( 50t )\n NumWheels ( 8 )\n ORTSFreightAnims ( WagonEmptyWeight ( 22t ) FreightWeightWhenFull ( 70t ) )\n");
    const auto keyed_masses = auto_mode_masses(keyed);
    check(std::abs(keyed_masses.tare - 22000.0f) < 1.0f && std::abs(keyed_masses.gross - 92000.0f) < 1.0f,
          "auto mode: WagonEmptyWeight and FreightWeightWhenFull give the tare and the gross (" + text(keyed_masses.tare) + ", " +
              text(keyed_masses.gross) + ")");
    const auto empty = wagon(" Mass ( 24t )\n NumWheels ( 8 )\n");
    const auto empty_masses = auto_mode_masses(empty);
    check(std::abs(empty_masses.tare - 24000.0f) < 1.0f && std::abs(empty_masses.gross - 94000.0f) < 1.0f &&
              auto_mode_load(empty.mass, empty_masses) == 0.0f,
          "auto mode: an empty car's file gives its tare, the load 0");
    const auto half = wagon(" Mass ( 60t )\n NumWheels ( 8 )\n");
    const auto half_masses = auto_mode_masses(half);
    check(std::abs(half_masses.tare - 26000.0f) < 1.0f && std::abs(auto_mode_load(half.mass, half_masses) - 0.5f) < 1e-4f,
          "auto mode: a four-axle car of 60 t, tare 26 t and gross 94 t: half loaded");
    const auto six = wagon(" Mass ( 141t )\n NumWheels ( 12 )\n");
    check(std::abs(auto_mode_masses(six).gross - 141000.0f) < 1.0f && auto_mode_load(six.mass, auto_mode_masses(six)) == 1.0f,
          "auto mode: a six-axle car of 141 t, loaded");
    check(auto_mode_fitted(empty), "auto mode: a freight car with the 483 has it");
    check(!auto_mode_fitted(openrts::formats::parse_wagon("Wagon ( w\n Type ( Carriage )\n Mass ( 50t )\n)")), "auto mode: not a coach");

    // The damper: the whole travel in 30 s at a steady pace, no overshoot;
    // none set yet: the load at once.
    check(step_auto_mode_damper(-1.0f, 0.7f, 0.01f) == 0.7f, "auto mode: the damper starts at the load");
    float set = 0.0f, highest = 0.0f;
    for (int k = 0; k < 1500; ++k) {
        set = step_auto_mode_damper(set, 1.0f, 0.01f);
        highest = (std::max)(highest, set);
    }
    check(std::abs(set - 0.5f) < 0.01f, "auto mode: the damper half way in 15 s (" + text(set) + ")");
    for (int k = 0; k < 2000; ++k) {
        set = step_auto_mode_damper(set, 1.0f, 0.01f);
        highest = (std::max)(highest, set);
    }
    check(set == 1.0f && highest <= 1.0f, "auto mode: the damper there in 30 s, no further");

    // The 483 on medium and the relay, the pipe held to a program.
    constexpr float h = 1.0f / 600.0f;
    struct Rig {
        DistributorState s{};
        float cylinder = 0.0f;
        float load = -1.0f;
    };
    const auto device = [](const bool mountain) {
        DistributorCar car;
        car.kind = DistributorKind::vr483;
        car.full_cylinder = auto_mode_control_full;
        car.auxiliary_volume = distributor_auxiliary_volume(DistributorKind::vr483);
        car.cylinder_volume = auto_mode_control_volume;
        car.load = DistributorLoad::medium;
        car.mountain = mountain;
        return car;
    };
    const auto run = [&](Rig& r, const DistributorCar& car, const float pipe, const float u, const float seconds, const float leak = 0.0f,
                         float* lowest = nullptr, float* top = nullptr) {
        for (int k = 0; k < static_cast<int>(seconds / h); ++k) {
            r.s.pipe = pipe;
            step_distributor(r.s, car, 0.0f, -1.0f, h);
            r.load = step_auto_mode_damper(r.load, u, h);
            step_auto_mode_relay(r.cylinder, r.s.auxiliary, auto_mode_target(r.s.cylinder, auto_mode_full_cylinder(r.load, 24000.0f)),
                                 car.auxiliary_volume, distributor_cylinder_volume, h);
            r.cylinder = (std::max)(r.cylinder - leak / 60.0f * h, 0.0f);
            if (lowest) *lowest = (std::min)(*lowest, r.cylinder);
            if (top) *top = (std::max)(*top, r.cylinder);
        }
    };
    const auto charged = [&](const bool mountain) {
        Rig r;
        r.s.pipe = r.s.auxiliary = r.s.reference = 5.0f;
        run(r, device(mountain), 5.0f, 0.0f, 120.0f);
        return r;
    };
    for (const float u : {0.0f, 0.5f, 1.0f}) {
        Rig r = charged(false);
        r.load = u;
        run(r, device(false), 3.5f, u, 60.0f);
        const float want = auto_mode_full_cylinder(u, 24000.0f);
        check(std::abs(r.cylinder - want) < 0.03f,
              "auto mode: full service at " + text(u * 100.0f) + " % fills the ТЦ to " + text(in_mpa(r.cylinder)) + " MPa (" + text(in_mpa(want)) + ")");
    }
    {
        // 4: lap with a leak of 0.6 atm a minute: the relay fills it again
        // from the ЗР while the 483 holds its line.
        Rig r = charged(false);
        r.load = 1.0f;
        run(r, device(false), 3.5f, 1.0f, 60.0f);
        const float zr = r.s.auxiliary;
        float lowest = 99.0f;
        run(r, device(false), 3.5f, 1.0f, 120.0f, 0.6f, &lowest);
        check(lowest > auto_mode_control_full - 0.05f, "auto mode: lap holds the ТЦ against a leak (" + text(lowest) + ")");
        check(r.s.auxiliary < zr - 0.1f, "auto mode: the leak's air comes from the ЗР (" + text(zr) + " -> " + text(r.s.auxiliary) + ")");
        // 5: released by the pipe back at 5, and stays released.
        run(r, device(false), 5.0f, 1.0f, 60.0f);
        check(r.cylinder < 0.05f, "auto mode: the 483 releasing lets the ТЦ out (" + text(r.cylinder) + ")");
        float top = 0.0f;
        run(r, device(false), 5.0f, 1.0f, 120.0f, 0.0f, nullptr, &top);
        check(top < 0.01f, "auto mode: released, the ТЦ is not filled again (" + text(top) + ")");
    }
    {
        // The mountain mode's graduated release: the pipe up from 3.5 to
        // 4.2 brings the ТЦ down part of the way, and it holds there.
        Rig r = charged(true);
        r.load = 1.0f;
        run(r, device(true), 3.5f, 1.0f, 60.0f);
        run(r, device(true), 4.2f, 1.0f, 40.0f);
        const float part = r.cylinder;
        float lowest = 99.0f, top = 0.0f;
        run(r, device(true), 4.2f, 1.0f, 30.0f, 0.0f, &lowest, &top);
        check(part > 0.3f * auto_mode_control_full && part < 0.75f * auto_mode_control_full && top - lowest < 0.05f,
              "auto mode: a release step in mountain mode lets the ТЦ part of the way down and holds it (" + text(part) + ")");
        run(r, device(true), 5.0f, 1.0f, 90.0f);
        check(r.cylinder < 0.05f, "auto mode: mountain mode, released fully at the РК (" + text(r.cylinder) + ")");
    }
    {
        // 6: the load jumps from empty to loaded while braked: the ТЦ climbs
        // with the damper, steadily, without overshooting.
        Rig r = charged(false);
        r.load = 0.0f;
        run(r, device(false), 3.5f, 0.0f, 60.0f);
        const float from = r.cylinder;
        float previous = r.cylinder, worst_fall = 0.0f, top = 0.0f;
        for (int k = 0; k < 50; ++k) {
            run(r, device(false), 3.5f, 1.0f, 1.0f, 0.0f, nullptr, &top);
            worst_fall = (std::max)(worst_fall, previous - r.cylinder);
            previous = r.cylinder;
            if (k == 4) check(r.cylinder < from + 0.3f * (auto_mode_control_full - from), "auto mode: a load's jump reaches the ТЦ slowly");
        }
        check(std::abs(r.cylinder - auto_mode_control_full) < 0.03f && worst_fall < 1e-4f && top < auto_mode_control_full + 0.03f,
              "auto mode: after the damper's travel the loaded ТЦ, never falling back, no overshoot (" + text(r.cylinder) + ")");
    }
}

} // namespace

int main() {
    using namespace openrts::simulation;

    // The built-in 292 and 483 on the stand: charged, a step brakes, a
    // release releases, full service is full, a slow fall does not brake,
    // emergency fills.
    for (const auto kind : {DistributorKind::vr292, DistributorKind::vr483}) {
        const std::string name = kind == DistributorKind::vr292 ? "292" : "483";
        const auto r = run_stand(car_of(kind), nullptr);
        check(r.error.empty(), name + ": no error");
        // The ЗР to 4.8 from the pipe held at 5.0: a 292's in 130-180 s
        // (Крылов §31), a 483's 78 l in about 4.5 min (Асадченко).
        float to48 = -1.0f;
        for (const auto& s : r.samples) {
            if (s.auxiliary >= 4.8f) {
                to48 = s.time;
                break;
            }
        }
        const bool in_time = kind == DistributorKind::vr292 ? to48 >= 130.0f && to48 <= 180.0f : to48 >= 240.0f && to48 <= 300.0f;
        check(in_time, name + ": the ЗР charges to 4.8 in its time (" + std::to_string(to48) + " s)");
        check(r.step_cylinder > 0.5f && r.step_cylinder < 2.5f, name + ": a 0.5 step brakes (" + std::to_string(r.step_cylinder) + ")");
        check(r.release > 0.0f && r.release < 60.0f, name + ": released after the step (" + std::to_string(r.release) + " s)");
        check(r.full_cylinder > 3.0f, name + ": full service is full (" + std::to_string(r.full_cylinder) + ")");
        check(r.creep < 0.05f, name + ": an overcharge removed slowly brakes nothing (" + std::to_string(r.creep) + ")");
        check(r.emergency_fill > 0.0f && r.emergency_fill < 15.0f && r.emergency_cylinder > 3.5f,
              name + ": emergency fills (" + std::to_string(r.emergency_fill) + " s)");
    }

    // The 292's plug: Д and УВ release and fill in emergency about twice as
    // slow as К (the research table: release К 9–12 s, Д 19–24 s; emergency
    // to 3.5 К 6–9 s, Д 12–16 s).
    {
        auto k = car_of(DistributorKind::vr292);
        auto d = k;
        d.plug = DistributorPlug::long_train;
        const auto rk = run_stand(k, nullptr);
        const auto rd = run_stand(d, nullptr);
        check(rd.release > rk.release * 1.6f, "292 Д releases slower than К (" + std::to_string(rk.release) + " / " + std::to_string(rd.release) + " s)");
        check(rd.emergency_fill > rk.emergency_fill * 1.6f && rd.emergency_fill <= 16.5f,
              "292 Д fills in emergency slower than К (" + std::to_string(rk.emergency_fill) + " / " + std::to_string(rd.emergency_fill) + " s)");
        check(rd.creep < 0.05f, "292 Д: still stable");
    }

    // The 483's load mode sets the full ТЦ; mountain mode releases in steps,
    // flat mode holds until the pipe is back at РК.
    {
        check(distributor_full_cylinder(DistributorKind::vr483, DistributorLoad::empty) < 2.0f &&
                  distributor_full_cylinder(DistributorKind::vr483, DistributorLoad::loaded) > 3.5f,
              "483: empty and loaded full ТЦ");
        check(effective_load(DistributorLoad::by_mass, 80000.0f) == DistributorLoad::loaded &&
                  effective_load(DistributorLoad::by_mass, 22000.0f) == DistributorLoad::empty &&
                  effective_load(DistributorLoad::empty, 80000.0f) == DistributorLoad::empty,
              "483: the load by mass until a hand sets it");
        // RTS content's force at the full cylinder of the mode the car's
        // mass gives: an empty file's MaxBrakeForce is its empty mode's.
        {
            openrts::formats::WagonDefinition wagon;
            wagon.kind = openrts::formats::WagonKind::freight;
            wagon.brakes.cylinder_pressure_for_max_force = 57.0f / 14.69f;
            const float full = wagon.brakes.cylinder_pressure_for_max_force;
            wagon.mass = 23300.0f;
            const float empty_at = brake_force_pressure(wagon);
            check(std::abs(empty_at - full * 1.5f / 3.8f) < 1e-3f, "483 empty file: its force at the empty mode's full ТЦ (" + std::to_string(empty_at) + ")");
            wagon.mass = 50000.0f;
            check(std::abs(brake_force_pressure(wagon) - full * 3.0f / 3.8f) < 1e-3f, "483 medium by mass: the medium mode's full ТЦ");
            wagon.mass = 93100.0f;
            check(brake_force_pressure(wagon) == full, "483 loaded file: as the content gives it");
            wagon.mass = 23300.0f;
            wagon.brakes.realistic_brake_force = 48000.0f;
            check(brake_force_pressure(wagon) == full, "ORTSBrakeForce: a real car's force at the content's pressure, every mode");
            wagon.brakes.realistic_brake_force = 0.0f;
            wagon.kind = openrts::formats::WagonKind::passenger;
            check(brake_force_pressure(wagon) == full, "a 292 car: as the content gives it");
        }
        auto empty = car_of(DistributorKind::vr483);
        empty.load = DistributorLoad::empty;
        empty.full_cylinder = distributor_full_cylinder(empty.kind, empty.load);
        const auto re = run_stand(empty, nullptr);
        check(re.full_cylinder < 1.6f, "483 empty: full service gives the empty ТЦ (" + std::to_string(re.full_cylinder) + ")");
        // Charge, a 1.0 step, then the pipe back up by 0.5 and held.
        const auto partial_release = [](const bool mountain, const float back_to = 4.5f) {
            auto car = car_of(DistributorKind::vr483);
            car.mountain = mountain;
            DistributorState s;
            const float h = 1.0f / 300.0f;
            const auto hold = [&](const float target, const float seconds) {
                for (float t = 0.0f; t < seconds; t += h) {
                    s.pipe = s.pipe < target ? (std::min)(s.pipe + 0.25f * h, target) : (std::max)(s.pipe - 0.25f * h, target);
                    step_distributor(s, car, 0.0f, -1.0f, h);
                }
            };
            hold(5.0f, 400.0f);
            hold(4.0f, 40.0f);
            const float applied = s.cylinder;
            hold(back_to, 40.0f);
            return std::pair{applied, s.cylinder};
        };
        // Flat: no graduated release; a rise of 0.15-0.3 over the braked
        // pipe releases fully (Крылов, table 9), a smaller one nothing.
        const auto [flat_applied, flat_after] = partial_release(false);
        const auto [small_applied, small_after] = partial_release(false, 4.1f);
        const auto [mountain_applied, mountain_after] = partial_release(true);
        check(flat_applied > 2.0f && flat_after < 0.1f,
              "483 flat: a rise of 0.5 releases fully (" + std::to_string(flat_applied) + " -> " + std::to_string(flat_after) + ")");
        check(std::abs(small_after - small_applied) < 0.05f,
              "483 flat: a rise of 0.1 releases nothing (" + std::to_string(small_applied) + " -> " + std::to_string(small_after) + ")");
        check(mountain_applied > 2.0f && mountain_after < mountain_applied * 0.75f && mountain_after > 0.5f,
              "483 mountain: a partial pipe rise releases part (" + std::to_string(mountain_applied) + " -> " + std::to_string(mountain_after) + ")");
        // A lone engine's I after a step (testers 2026-12-23): the pipe up
        // to its main reservoir's 7.9 for 5 s, then in II down to the УР's
        // 5.45 in a second. Released, it stays released: until then the РК
        // took the pipe's air through holes 27 and the drop braked it again.
        {
            auto car = car_of(DistributorKind::vr483);
            DistributorState s;
            const float h = 1.0f / 300.0f;
            const auto hold = [&](const float target, const float seconds, const float rate) {
                for (float t = 0.0f; t < seconds; t += h) {
                    s.pipe = s.pipe < target ? (std::min)(s.pipe + rate * h, target) : (std::max)(s.pipe - rate * h, target);
                    step_distributor(s, car, 0.0f, -1.0f, h);
                }
            };
            hold(5.0f, 400.0f, 0.25f);
            hold(4.4f, 40.0f, 0.25f);
            const float applied = s.cylinder;
            hold(7.9f, 5.0f, 3.0f);
            hold(5.45f, 60.0f, 2.5f);
            check(applied > 1.0f && s.cylinder < 0.1f && !s.braking,
                  "483 flat: I after a step, then II: released and stays (" + std::to_string(applied) + " -> " + std::to_string(s.cylinder) +
                      ", РК " + std::to_string(s.reference) + ")");
        }
        // The stand (Крылов p. 153): from empty, the pipe held at 5.0, the
        // ЗК to 0.12 MPa in 20-35 s, the РК (from the ЗК) in 65-95 s.
        {
            auto car = car_of(DistributorKind::vr483);
            DistributorState s;
            s.spool = 0.0f;
            const float h = 1.0f / 300.0f;
            float zk_at = -1.0f, rk_at = -1.0f;
            for (float t = 0.0f; t < 200.0f && rk_at < 0.0f; t += h) {
                s.pipe = 5.0f;
                step_distributor(s, car, 0.0f, -1.0f, h);
                if (zk_at < 0.0f && s.spool >= 1.2f) zk_at = t;
                if (rk_at < 0.0f && s.reference >= 1.2f) rk_at = t;
            }
            check(zk_at >= 20.0f && zk_at <= 35.0f && rk_at >= 65.0f && rk_at <= 95.0f && !s.braking,
                  "483 on the stand: the ЗК 1.2 in 20-35 s, the РК in 65-95 s (" + std::to_string(zk_at) + ", " + std::to_string(rk_at) + ")");
        }
    }

    // The Luau 292 matches the built-in one.
    {
        const std::string path = std::string(OPENRTS_SOURCE_DIR) + "/sdk/luau/vr292.luau";
        std::string error;
        auto script = ScriptDistributor::load(read(path), "vr292.luau", error);
        check(script != nullptr, "the Luau 292 loads: " + error);
        if (script) {
            for (const auto plug : {DistributorPlug::short_train, DistributorPlug::long_train}) {
                auto car = car_of(DistributorKind::vr292);
                car.plug = plug;
                const auto native = run_stand(car, nullptr);
                const auto luau = run_stand(car, script.get());
                const std::string name = plug == DistributorPlug::short_train ? " (К)" : " (Д)";
                check(luau.error.empty(), "the Luau 292 runs: " + luau.error);
                check(native.samples.size() == luau.samples.size(), "as many samples" + name);
                float most = 0.0f;
                for (std::size_t k = 0; k < native.samples.size() && k < luau.samples.size(); ++k) {
                    most = (std::max)({most, std::abs(native.samples[k].cylinder - luau.samples[k].cylinder),
                                       std::abs(native.samples[k].auxiliary - luau.samples[k].auxiliary)});
                }
                check(most < 0.01f, "the Luau 292 gives the built-in one's ТЦ and ЗР" + name + " (most apart " + std::to_string(most) + ")");
            }
        }
    }

    // Luau: a syntax error with its line, no step, a runtime error, an
    // endless loop stopped, no file access.
    {
        std::string error;
        check(!ScriptDistributor::load("function step(c, dt)\n  c.tc = = 1\nend\n", "bad.luau", error) &&
                  error.find("bad.luau:2") != std::string::npos,
              "a syntax error names the file and the line: " + error);
        error.clear();
        check(!ScriptDistributor::load("local x = 1\n", "nostep.luau", error) && error.find("step") != std::string::npos,
              "a script without step(c, dt) is refused");
        auto failing = ScriptDistributor::load("function step(c, dt)\n  error('сломано')\nend\n", "fails.luau", error);
        check(failing != nullptr, "a script that fails only when run loads");
        if (failing) {
            DistributorState state;
            check(!failing->step(state, car_of(DistributorKind::vr292), 0.0f, -1.0f, 0.01f, error) &&
                      error.find("сломано") != std::string::npos,
                  "its error comes back: " + error);
        }
        auto endless = ScriptDistributor::load("function step(c, dt)\n  while true do end\nend\n", "loop.luau", error);
        check(endless != nullptr, "an endless loop loads");
        if (endless) {
            DistributorState state;
            check(!endless->step(state, car_of(DistributorKind::vr292), 0.0f, -1.0f, 0.01f, error) &&
                      error.find("operations limit") != std::string::npos,
                  "an endless loop is stopped by the operations limit: " + error);
        }
        check(!ScriptDistributor::load("local f = io.open('x')\nfunction step(c, dt) end\n", "io.luau", error),
              "no io: files cannot be opened");
    }

    // A 292 brakes on a first step of 0.3 from any charging pressure (until
    // 2026-11-17 not above a pipe of 4.9: from 5.2 a 0.3 step braked nothing).
    for (const float charged : {5.0f, 5.2f, 5.4f}) {
        auto car = car_of(DistributorKind::vr292);
        DistributorState s;
        s.pipe = s.auxiliary = s.reference = charged;
        constexpr float h = 1.0f / 300.0f;
        for (float t = 0.0f; t < 15.0f; t += h) {
            s.pipe = (std::max)(charged - 0.25f * t, charged - 0.3f); // V at 0.25 atm/s, then a lap
            step_distributor(s, car, t < 1.2f ? -0.25f : 0.0f, -1.0f, h);
        }
        check(s.braking && s.cylinder > 0.5f, "292: a 0.3 step from " + std::to_string(charged) + " brakes (" + std::to_string(s.cylinder) + ")");
    }

    // ЭВР 305 (Крылов, «Автоматические тормоза подвижного состава», 1983,
    // §39): 3 atm in 2.5-3.5 s; released from 3.5 to 0.4 in 8-10 s (305-000,
    // 1.3 mm) or 3.5-4.5 s (305-001, 2.0 mm), whatever the 292's plug; the
    // wire dead, its valves let go; a lap holds; the 292 still answers the pipe.
    {
        constexpr float h = 1.0f / 300.0f;
        struct Times {
            float fill = -1.0f, release = -1.0f, held{}, dead = -1.0f, empty = -1.0f;
        };
        const auto run = [&](const DistributorKind kind, const DistributorPlug plug, const float pace = 1.0f) {
            auto car = car_of(kind);
            car.ep = true;
            car.plug = plug;
            car.ep_fill = pace;
            DistributorState s;
            s.pipe = s.auxiliary = s.reference = 5.0f;
            Times out;
            const auto step = [&](const EpCommand command, const float ep, const float seconds) {
                for (float t = 0.0f; t < seconds; t += h) {
                    s.pipe = 5.0f; // a locomotive's valve holds the pipe charged
                    step_distributor(s, car, 0.0f, ep, h, command);
                }
            };
            float t = 0.0f;
            while (s.cylinder < 3.0f && t < 10.0f) {
                s.pipe = 5.0f;
                step_distributor(s, car, 0.0f, 0.0f, h, EpCommand::apply);
                t += h;
            }
            out.fill = t;
            while (s.cylinder < 3.5f && t < 20.0f) {
                s.pipe = 5.0f;
                step_distributor(s, car, 0.0f, 0.0f, h, EpCommand::apply);
                t += h;
            }
            step(EpCommand::hold, 0.0f, 5.0f);
            out.held = s.cylinder;
            t = 0.0f;
            while (s.cylinder > 0.4f && t < 30.0f) {
                s.pipe = 5.0f;
                step_distributor(s, car, 0.0f, 0.0f, h, EpCommand::release);
                t += h;
            }
            out.release = t;
            // On to the air: the orifice's tail ends (2026-11-17).
            while (s.cylinder > 0.01f && t < 30.0f) {
                s.pipe = 5.0f;
                step_distributor(s, car, 0.0f, 0.0f, h, EpCommand::release);
                t += h;
            }
            out.empty = t;
            // Applied again, then the wire dead (no command, no target).
            step(EpCommand::release, 0.0f, 15.0f);
            step(EpCommand::apply, 0.0f, 3.0f);
            t = 0.0f;
            while (s.cylinder > 0.4f && t < 30.0f) {
                s.pipe = 5.0f;
                step_distributor(s, car, 0.0f, -1.0f, h, EpCommand::target);
                t += h;
            }
            out.dead = t;
            return out;
        };
        const auto coach = run(DistributorKind::evr305, DistributorPlug::short_train);
        const auto coach_long = run(DistributorKind::evr305, DistributorPlug::long_train);
        const auto emu = run(DistributorKind::evr305_001, DistributorPlug::short_train);
        check(coach.fill >= 2.5f && coach.fill <= 3.5f, "305: 3 atm in 2.5-3.5 s (" + std::to_string(coach.fill) + " s)");
        // A train's own pace (Train::scatter_ep_fill): 1.2 atm/s fills faster.
        const auto quick = run(DistributorKind::evr305, DistributorPlug::short_train, 1.2f);
        check(quick.fill < coach.fill * 0.9f, "305: a quicker train's ЭВР fill faster (" + std::to_string(quick.fill) + " s)");
        check(std::abs(coach.held - 3.5f) < 0.05f, "305: a lap holds the cylinder (" + std::to_string(coach.held) + ")");
        check(coach.release >= 8.0f && coach.release <= 10.0f, "305-000: 3.5 to 0.4 in 8-10 s (" + std::to_string(coach.release) + " s)");
        check(std::abs(coach_long.release - coach.release) < 0.1f, "305: the release is the 305's, not the 292 plug's (Д " +
                                                                       std::to_string(coach_long.release) + " s)");
        check(emu.release >= 3.5f && emu.release <= 4.5f, "305-001: 3.5 to 0.4 in 3.5-4.5 s (" + std::to_string(emu.release) + " s)");
        check(emu.empty < 6.5f, "305-001: 3.5 to the air within 6.5 s (" + std::to_string(emu.empty) + " s)");
        check(coach.empty < 14.5f, "305-000: 3.5 to the air within 14.5 s (" + std::to_string(coach.empty) + " s)");
        check(coach.dead > 0.0f && coach.dead < 12.0f, "305: the wire dead, the brakes release (" + std::to_string(coach.dead) + " s)");

        // A DLL's target: the cylinder goes to it and back down to a lower one.
        auto car = car_of(DistributorKind::evr305);
        car.ep = true;
        DistributorState s;
        s.pipe = s.auxiliary = s.reference = 5.0f;
        const auto hold_for = [&](const float ep, const float seconds) {
            for (float t = 0.0f; t < seconds; t += h) {
                s.pipe = 5.0f;
                step_distributor(s, car, 0.0f, ep, h);
            }
        };
        hold_for(2.0f, 5.0f);
        check(std::abs(s.cylinder - 2.0f) < 0.05f, "305: a DLL's target of 2.0 (" + std::to_string(s.cylinder) + ")");
        hold_for(1.0f, 8.0f);
        check(std::abs(s.cylinder - 1.0f) < 0.05f, "305: down to a target of 1.0 (" + std::to_string(s.cylinder) + ")");
        // The 292 behind it answers a pipe reduction with the ЭПТ holding.
        for (float t = 0.0f; t < 10.0f; t += h) {
            s.pipe = (std::max)(5.0f - t * 0.25f, 4.2f);
            step_distributor(s, car, -0.25f, 1.0f, h, EpCommand::hold);
        }
        // (The ЗР not yet charged again: the 292 gives 3 x (ЗР - pipe).)
        check(s.cylinder > 1.4f, "305: a pipe reduction brakes through its 292 above what the ЭПТ holds (" + std::to_string(s.cylinder) + ")");

        // In an emergency (the 395's VI) the line's apply still fills the
        // РК from the ЗР, and its relay the ТЦ ahead of the 292's emergency
        // filling (testers 2026-12-17: after an ЭПТ step of 1 atm, VI added
        // nothing to the ЭПТ); the wire dead lets the РК go. 2 s of it.
        const auto emergency = [&](const EpCommand command, const float ep) {
            auto c = car_of(DistributorKind::evr305_001);
            c.ep = true;
            DistributorState e;
            e.pipe = 0.0f;
            e.auxiliary = e.reference = 5.0f;
            e.cylinder = e.ep_chamber = 1.0f; // the step before
            e.ep_side = true;
            e.emergency = true;
            for (float t = 0.0f; t < 2.0f; t += h) {
                e.pipe = 0.0f;
                step_distributor(e, c, 0.0f, ep, h, command);
            }
            return e;
        };
        const auto applied = emergency(EpCommand::apply, 0.0f);
        const auto dead = emergency(EpCommand::target, -1.0f);
        check(applied.ep_chamber > 2.5f && applied.cylinder > 2.5f,
              "305 in emergency: the line's apply fills its РК and ТЦ (" + std::to_string(applied.ep_chamber) + ", " +
                  std::to_string(applied.cylinder) + ")");
        check(applied.cylinder > dead.cylinder + 0.5f, "305 in emergency: the ЭПТ fills ahead of the 292 alone (" +
                                                           std::to_string(dead.cylinder) + ")");
        check(dead.ep_chamber < 0.5f, "305 in emergency, the wire dead: its РК lets go (" + std::to_string(dead.ep_chamber) + ")");
    }

    // The 395's ЭПТ (driver_valve.hpp): commands with the realistic air, and
    // its demand gone when switched off.
    {
        ValveState state;
        ValveInputs in;
        in.pipe = 5.0f;
        in.main_reservoir = 8.0f;
        in.realistic = true;
        in.ep_on = true;
        const auto at = [&](const ValvePosition position) { return step_valve_395(state, position, in, 0.1f); };
        check(at(ValvePosition::ep_service).ep_command == EpCommand::apply, "VЭ: apply");
        check(at(ValvePosition::service).ep_command == EpCommand::apply, "V: apply");
        check(at(ValvePosition::lap).ep_command == EpCommand::hold && at(ValvePosition::lap_feed).ep_command == EpCommand::hold,
              "III and IV: hold");
        check(at(ValvePosition::running).ep_command == EpCommand::release && at(ValvePosition::charge).ep_command == EpCommand::release,
              "I and II: release");
        for (int k = 0; k < 40; ++k) at(ValvePosition::ep_service);
        in.ep_on = false;
        check(at(ValvePosition::lap).ep_value < 0.0f, "the ЭПТ off: no demand");
        in.ep_on = true;
        check(at(ValvePosition::lap).ep_value == 0.0f, "switched on again in a lap: the old demand does not come back");
        in.realistic = false;
        check(at(ValvePosition::ep_service).ep_command == EpCommand::target, "the RTS model: a target");
    }

    // The 418's channels (cab_brakes.hpp): an application begins with its
    // additional discharge once; the ТЦ channel goes on to the target even
    // with the cylinder let off outside (the engine's own release, the 254),
    // and a slow fall (an overcharge going) starts nothing.
    for (const auto kind : {DistributorKind::vr483, DistributorKind::vr292}) {
        const auto car = car_of(kind);
        const std::string name = kind == DistributorKind::vr483 ? "483" : "292";
        DistributorState s{.pipe = 5.0f, .auxiliary = 5.0f, .cylinder = 0.0f, .reference = 5.0f};
        constexpr float h = 1.0f / 300.0f;
        int discharges = 0;
        for (int i = 0; i < 300 * 20; ++i) { // the pipe 5.0 down by 0.6 at 0.2 atm/s, held
            s.discharge = false;
            if (s.pipe > 4.4f) s.pipe -= 0.2f * h;
            step_distributor(s, car, i * h < 3.0f ? -0.2f : 0.0f, -1.0f, h);
            if (s.discharge) ++discharges;
        }
        check(discharges == 1, name + ": one additional discharge (" + std::to_string(discharges) + ")");
        const float channel = s.channel;
        s.cylinder = 0.0f; // let off outside the distributor (the engine's own release)
        step_distributor(s, car, 0.0f, -1.0f, h);
        check(channel > 1.0f && s.channel >= channel - 1e-4f,
              name + ": the ТЦ channel stays at its target with the cylinder let off (" + std::to_string(s.channel) + ")");
        DistributorState slow{.pipe = 5.4f, .auxiliary = 5.4f, .cylinder = 0.0f, .reference = 5.4f};
        int slow_discharges = 0;
        for (int i = 0; i < 300 * 150; ++i) { // 5.4 to 5.0 at the stabiliser's 0.15 atm a minute
            slow.discharge = false;
            if (slow.pipe > 5.0f) slow.pipe -= 0.15f / 60.0f * h;
            step_distributor(slow, car, -0.0025f, -1.0f, h);
            if (slow.discharge) ++slow_discharges;
        }
        check(slow_discharges == 0, name + ": an overcharge going makes no additional discharge");
    }
    auto_mode_checks();
    if (failures == 0) std::cout << "distributor: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
