// openRTS's cab brake devices (simulation/cab_brakes.hpp, the
// replacement of Brakes.dll's, docs/brakes-dll-replacement.md): each does
// what the installed Brakes.dll's does in runs, with its
// numbers, and the openRTS numbers differ where the books say.
#include <algorithm>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include <openrts/simulation/cab_brakes.hpp>
#include <openrts/simulation/train.hpp>

namespace {

using namespace openrts::simulation;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }
}

bool near(const float a, const float b, const float within = 0.01f) { return std::abs(a - b) <= within; }

constexpr float dt = 1.0f / 30.0f;

struct Rig {
    CabBrakeState state;
    CabBrakeControls controls;
    CabBrakeAir air{.pipe = 5.0f, .main_reservoir = 8.5f};
    CabBrakeNumbers numbers = CabBrakeNumbers::brakes_dll();
    CabBrakeOutput out;
    // The car's cylinder after its ЭПТ as RTS's air has it: at the ЭПТ's
    // level, no higher than this (what its ЗР lets through: 0 no air); < 0
    // leaves the cylinder as set.
    float ep_supply = -1.0f;
    explicit Rig(const float ur = 5.0f) { state.valve.equalising = ur; }
    void step() {
        out = step_cab_brakes(state, controls, air, numbers, dt);
        if (ep_supply >= 0.0f) air.cylinder = (std::min)(controls.multiple_unit ? state.ep_own : state.valve.ep_target, ep_supply);
    }
    // `seconds` of steps; the pipe follows the УР as the relay holds it.
    void run(const float seconds, const bool pipe_follows = false) {
        for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
            step();
            if (pipe_follows && out.equalising >= 0.0f) air.pipe = out.equalising;
        }
    }
};

void valve() {
    // II charges the УР to the charging pressure: Brakes.dll's 0.1 below it.
    for (const bool books : {false, true}) {
        Rig rig(0.0f);
        if (books) rig.numbers = CabBrakeNumbers::openrts();
        rig.controls.charging = 4.6f;
        rig.run(60.0f);
        const float expected = books ? 4.6f : 4.5f;
        check(near(rig.out.equalising, expected, 0.02f), std::string("II charges the УР to ") + std::to_string(expected) +
                                                              " (" + (books ? "openRTS" : "Brakes.dll") + "): " +
                                                              std::to_string(rig.out.equalising));
    }
    {
        // At most 0.25 atm/s on the way (Brakes.dll's after a full service);
        // the books' through the 1.6 mm hole from the space over the
        // equalising piston, (space - УР) / 20 s.
        Rig rig(0.0f);
        rig.run(5.0f);
        check(rig.out.equalising_kept <= 1.26f && rig.out.equalising_kept > 1.2f,
              "II: the УР up 0.25 atm/s: " + std::to_string(rig.out.equalising_kept));
        Rig books(0.0f);
        books.numbers = CabBrakeNumbers::openrts();
        books.run(5.0f);
        // The books' at one rate, 0 to the charge in 40 s (testers
        // 2026-12-10: a straight line, not quick to 4 and creeping on).
        check(near(books.out.equalising_kept, 0.625f, 0.02f), "II (books): the УР at 5.0 / 40 s: " + std::to_string(books.out.equalising_kept));
        // Meanwhile the relay goes by the space over the equalising piston,
        // at the charging pressure: the pipe charged from empty runs ahead of
        // the УР (Крылов, p. 100; Brakes.dll's pipe to max(УР, T); testers
        // 2026-12-03). The УР's gauge shows the УР.
        check(near(rig.out.equalising, 4.9f, 0.01f) && near(rig.out.gauge_equalising, rig.out.equalising_kept, 0.001f),
              "II from empty: the relay at the charge, the gauge at the УР: " + std::to_string(rig.out.equalising) + ", " +
                  std::to_string(rig.out.gauge_equalising));
        // The books': the 394's peak, the space over the charge while the
        // reducer feeds it faster than the hole passes the air on (testers
        // 2026-12-03, Крылов 1980 p. 77).
        check(books.out.equalising > 6.9f && books.out.equalising < 7.3f && near(books.out.gauge_equalising, books.out.equalising_kept, 0.001f),
              "II (books) from empty: the relay over the charge: " + std::to_string(books.out.equalising));
        // A straight line on: 2.5 at 20 s, the charge at 40.
        books.run(15.0f);
        check(near(books.out.equalising_kept, 2.5f, 0.03f), "II (books): the УР at 20 s: " + std::to_string(books.out.equalising_kept));
        books.run(20.5f);
        check(near(books.out.equalising_kept, 5.0f, 0.01f), "II (books): the УР at the charge by 40 s: " + std::to_string(books.out.equalising_kept));
        books.run(55.0f);
        check(near(books.out.equalising, 5.0f, 0.005f) && near(books.out.equalising_kept, 5.0f, 0.005f),
              "II (books) from empty: the relay and the УР at the charge in 60 s: " + std::to_string(books.out.equalising) + ", " +
                  std::to_string(books.out.equalising_kept));
        books.run(300.0f);
        check(near(books.out.equalising, 5.0f, 0.002f) && near(books.out.equalising_kept, 5.0f, 0.002f),
              "II (books): the УР held at the charge against the stabiliser: " + std::to_string(books.out.equalising_kept));
    }
    {
        // The books': the УР fills in II at one rate whatever the main
        // reservoir holds (testers 2026-12-05: 30 s at 6, 23 s at 8.5 was
        // wrong), after a full service 3.5 to 4.9.
        const auto fill = [](const float main_reservoir) {
            Rig rig(3.5f);
            rig.numbers = CabBrakeNumbers::openrts();
            rig.air.main_reservoir = main_reservoir;
            float t = 0.0f;
            while (rig.state.valve.equalising < 4.9f && t < 120.0f) {
                rig.run(dt);
                t += dt;
            }
            return t;
        };
        const float low = fill(6.0f), high = fill(8.5f);
        check(std::abs(low - high) < 0.5f && low > 5.0f && low < 60.0f,
              "II (books): the УР fills alike at MR 6 and 8.5: " + std::to_string(low) + " s, " + std::to_string(high) + " s");
    }
    {
        // The peak by where the УР starts: from empty the most, let off after
        // a step the least, after a full service between; none at the
        // charge (the УР there, II set again).
        const auto peak = [](const float from) {
            Rig rig(from);
            rig.numbers = CabBrakeNumbers::openrts();
            rig.run(dt);
            return rig.out.equalising - 5.0f;
        };
        const float empty = peak(0.0f), step = peak(4.5f), full = peak(3.5f), charged = peak(5.0f);
        check(empty > 1.8f && step > 0.6f && step < 1.0f && full > step && full < empty && near(charged, 0.0f, 0.001f),
              "II (books): the peak from empty, after a step, after a full service, at the charge: " + std::to_string(empty) + ", " +
                  std::to_string(step) + ", " + std::to_string(full) + ", " + std::to_string(charged));
    }
    {
        // The stabiliser takes an overcharge off at 0.002 atm/s.
        Rig rig(6.0f);
        rig.run(100.0f);
        check(near(rig.out.equalising, 5.8f, 0.01f), "II: 6.0 to 5.8 in 100 s: " + std::to_string(rig.out.equalising));
    }
    {
        // I: up to 0.18 atm/s, to the main reservoir at most.
        Rig rig(5.0f);
        rig.controls.valve = ValvePosition::charge;
        rig.run(5.0f);
        check(near(rig.out.equalising, 5.9f, 0.02f), "I: the УР up 0.18 atm/s: " + std::to_string(rig.out.equalising));
        rig.run(60.0f);
        check(near(rig.out.equalising, 8.5f, 0.02f), "I: the УР at most the main reservoir: " + std::to_string(rig.out.equalising));
    }
    {
        // V lowers the УР 0.22 atm/s while the handle rests there, VЭ 0.03.
        Rig rig(5.0f);
        rig.controls.valve = ValvePosition::service;
        rig.run(2.0f);
        check(near(rig.out.equalising, 4.56f), "V: the УР down 0.22 atm/s: " + std::to_string(rig.out.equalising));
        rig.controls.valve_resting = false;
        rig.run(2.0f);
        check(near(rig.out.equalising, 4.56f), "V passed through: the УР stays");
        rig.controls.valve_resting = true;
        rig.controls.valve = ValvePosition::ep_service;
        rig.run(10.0f);
        check(near(rig.out.equalising, 4.26f), "VЭ: the УР down 0.03 atm/s: " + std::to_string(rig.out.equalising));
    }
    {
        // III: the УР after the pipe, down only, at most 0.1 atm/s; no feed.
        Rig rig(5.0f);
        rig.controls.valve = ValvePosition::lap;
        rig.air.pipe = 4.0f;
        rig.run(3.0f);
        check(near(rig.out.equalising, 4.7f), "III: the УР down 0.1 atm/s to the pipe: " + std::to_string(rig.out.equalising));
        check(!rig.out.feed, "III: the relay does not feed the pipe");
        rig.run(20.0f);
        check(near(rig.out.equalising, 4.0f), "III: the УР stops at the pipe");
        rig.air.pipe = 4.5f;
        rig.run(2.0f);
        check(near(rig.out.equalising, 4.0f), "III: the УР does not rise with the pipe");
        rig.controls.valve = ValvePosition::lap_feed;
        rig.run(1.0f);
        check(rig.out.feed && near(rig.out.equalising, 4.0f), "IV: the УР held, the pipe fed");
    }
    {
        // VI: the pipe opened at the engine, the УР out 0.4 atm/s.
        Rig rig(5.0f);
        rig.controls.valve = ValvePosition::emergency;
        rig.run(2.0f);
        check(rig.out.emergency, "VI opens the pipe");
        check(near(rig.out.equalising, 4.2f), "VI: the УР down 0.4 atm/s: " + std::to_string(rig.out.equalising));
    }
    {
        // Cut off (the 367, double traction, the separating cock): the
        // pipe is not held, the УР kept; an emergency cock opens it all the same.
        Rig rig(5.0f);
        rig.controls.cut_off = true;
        rig.run(1.0f);
        check(rig.out.equalising < 0.0f && near(rig.out.equalising_kept, 5.0f, 0.02f), "cut off: the pipe not held, the УР kept");
        rig.controls.emergency = true;
        rig.run(dt);
        check(rig.out.emergency, "the ЭТ / a stop valve / the ЭПК open the pipe with the valve cut off");
    }
    {
        // The 367 shut: off the pipe and off its feed. I and II raise
        // nothing (testers 2026-11-23: the ВЛ10's УР charged), V lowers it;
        // double traction and the separating cock leave the feed.
        for (const auto position : {ValvePosition::charge, ValvePosition::running}) {
            Rig rig(3.5f);
            rig.controls.valve = position;
            rig.controls.cut_off = rig.controls.unfed = true;
            rig.run(10.0f);
            check(near(rig.out.equalising_kept, 3.5f, 0.02f) && rig.out.equalising < 0.0f,
                  "the 367 shut: the УР not charged in I / II: " + std::to_string(rig.out.equalising_kept));
        }
        Rig vented(5.0f);
        vented.controls.valve = ValvePosition::service;
        vented.controls.cut_off = vented.controls.unfed = true;
        vented.run(2.0f);
        check(vented.out.equalising_kept < 4.9f, "the 367 shut: V still lowers the УР: " + std::to_string(vented.out.equalising_kept));
        // VЭ and VI too: the valve lets the УР out through its own ports
        // (Крылов 1983, pp. 101-102), which neither the 367 nor the cocks
        // shut; the pipe stays as it is (not held, not vented by VI).
        for (const auto position : {ValvePosition::ep_service, ValvePosition::emergency}) {
            for (const bool unfed : {true, false}) {
                Rig rig(5.0f);
                rig.numbers = CabBrakeNumbers::openrts();
                rig.controls.valve = position;
                rig.controls.cut_off = true;
                rig.controls.unfed = unfed;
                rig.run(5.0f);
                const std::string name = std::string(position == ValvePosition::emergency ? "VI" : "VЭ") +
                                         (unfed ? " with the 367 shut" : " with the separating cock shut");
                check(rig.out.equalising_kept < 4.95f && rig.out.equalising < 0.0f && !rig.out.emergency,
                      name + ": the УР lets out, the pipe not worked: " + std::to_string(rig.out.equalising_kept));
            }
        }
        Rig fed(3.5f);
        fed.controls.valve = ValvePosition::running;
        fed.controls.cut_off = true; // double traction, the separating cock
        fed.run(10.0f);
        check(fed.out.equalising_kept > 3.6f, "cut off from the pipe only: II still charges the УР: " + std::to_string(fed.out.equalising_kept));
    }
    {
        // The train's DLL keeps the УР (var + 32 0x4000).
        Rig rig(5.0f);
        rig.controls.valve = ValvePosition::service;
        rig.controls.keep_equalising = true;
        rig.run(2.0f);
        check(near(rig.out.equalising, 5.0f), "the УР kept by the train's DLL");
    }
}

void ept() {
    Rig rig(5.0f);
    rig.controls.ep_on = true;
    rig.run(dt);
    check(rig.out.systems == 3 && rig.out.ep_command == EpCommand::release && rig.out.ep_value >= 0.0f, "ЭПТ in II: release");
    check(rig.out.lamp_ep_on && !rig.out.lamp_ep_hold && !rig.out.lamp_ep_brake, "ЭПТ in II: lamp О only");
    check(near(rig.out.ep_volts, 50.0f) && near(rig.out.ep_amps, 0.0f), "ЭПТ in II: 50 V");
    rig.controls.valve = ValvePosition::ep_service;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::apply && rig.out.lamp_ep_brake && !rig.out.lamp_ep_hold, "ЭПТ in VЭ: apply, lamp Т");
    check(near(rig.out.ep_volts, 40.0f) && near(rig.out.ep_amps, 5.0f), "ЭПТ braking: 40 V, 5 A");
    rig.controls.valve = ValvePosition::lap_feed;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::hold && rig.out.lamp_ep_hold && !rig.out.lamp_ep_brake, "ЭПТ in IV: hold, lamp П");
    rig.controls.ep_release_button = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::hold, "the release button does not undo the handle's hold");
    rig.controls.ep_release_button = false;
    // A locomotive's Brakes.dll (BR_MODE 0): the train's DLL's requests are
    // the line's (its EPTValue goes to the train).
    rig.controls.valve = ValvePosition::running;
    rig.controls.ep_apply_asked = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::apply && rig.out.ep_own_command == EpCommand::apply,
          "the train's DLL applies the ЭПТ (var + 32 0x20)");
    rig.controls.ep_apply_asked = false;
    rig.controls.ep_hold_asked = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::hold, "the train's DLL holds it (0x10)");
    rig.controls.ep_hold_asked = false;
    rig.controls.multiple_unit = true;
    rig.controls.valve = ValvePosition::service;
    rig.run(dt);
    check(rig.out.lamp_ep_hold && rig.out.lamp_ep_brake, "BR_MODE 1: lamp П braking too");
    check(rig.out.ep_command == EpCommand::apply && rig.out.ep_own_command == EpCommand::apply,
          "BR_MODE 1: the handle's apply goes to the line");
    {
        // BR_MODE 1: the train's DLL's requests stay its own car's (each
        // car's Brakes.dll builds its own EP pressure; an ЭП2Д braking by
        // its trailer cars, its motor cars on the electric brake alone).
        Rig mu(5.0f);
        mu.ep_supply = 5.0f;
        mu.controls.ep_on = true;
        mu.controls.multiple_unit = true;
        mu.controls.ep_hold_asked = mu.controls.ep_apply_asked = true;
        std::vector<std::uint16_t> sounds;
        for (float t = 0.0f; t < 2.0f - 1e-4f; t += dt) {
            mu.step();
            sounds.insert(sounds.end(), mu.out.sounds.begin(), mu.out.sounds.end());
        }
        check(mu.out.ep_command == EpCommand::release && mu.out.ep_value >= 0.0f && mu.out.ep_value < 0.05f,
              "BR_MODE 1: the train's DLL's apply stays off the line");
        check(mu.out.ep_own_command == EpCommand::apply && near(mu.out.ep_own_value, 2.0f, 0.05f),
              "BR_MODE 1: it applies the car's own ЭПТ at 1 atm/s: " + std::to_string(mu.out.ep_own_value));
        check(std::count(sounds.begin(), sounds.end(), std::uint16_t{134}) == 1, "BR_MODE 1: the car's own ЭПТ applying sounds (134)");
        mu.controls.ep_apply_asked = false;
        mu.run(1.0f);
        check(mu.out.ep_own_command == EpCommand::hold && near(mu.out.ep_own_value, 2.0f, 0.05f), "BR_MODE 1: its hold (0x10) holds the car's own");
        mu.controls.ep_hold_asked = false;
        mu.run(10.0f);
        check(mu.out.ep_own_command == EpCommand::release && mu.out.ep_own_value < 0.01f, "BR_MODE 1: let go, the car's own released");
        // The КПТ commanding the ЭПТ (the ЭП2Д's ППТ at 0) is the cab's
        // device: every car's.
        mu.controls.ep_hold_controller = mu.controls.ep_apply_controller = true;
        mu.run(dt);
        check(mu.out.ep_command == EpCommand::apply && mu.out.ep_own_command == EpCommand::apply, "BR_MODE 1: the КПТ's apply goes to the line");
        mu.controls.ep_apply_controller = false;
        mu.run(dt);
        check(mu.out.ep_command == EpCommand::hold, "BR_MODE 1: the КПТ's hold too");
        mu.controls.valve = ValvePosition::emergency;
        mu.controls.ep_hold_asked = mu.controls.ep_apply_asked = true;
        mu.run(dt);
        check(mu.out.ep_command == EpCommand::apply && mu.out.ep_own_command == EpCommand::apply && mu.out.ep_own_value >= 0.0f,
              "BR_MODE 1: VI applies the line and the car's own ЭПТ");
        mu.controls.valve = ValvePosition::running;
        mu.controls.ep_hold_controller = false;
        mu.controls.emergency = true;
        mu.run(dt);
        check(mu.out.ep_own_value < 0.0f, "BR_MODE 1: an emergency not of the handle takes the car's own ЭПТ away too");
    }
    rig.controls.valve = ValvePosition::running;
    rig.controls.ep_apply_button = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::apply, "the apply button");
    rig.controls.ep_apply_button = false;
    // VI: the 395's controller applies the ЭПТ as in V, the pipe vented
    // besides (testers 2026-12-17: in VI the ЭПТ added nothing).
    rig.controls.valve = ValvePosition::emergency;
    rig.run(dt);
    check(rig.out.ep_value >= 0.0f && rig.out.ep_command == EpCommand::apply && rig.out.emergency && rig.out.lamp_ep_brake,
          "VI applies the ЭПТ, the pipe vented");
    // ... the ЭПК tripped as well: the handle's VI still applies it.
    rig.controls.epk = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::apply, "VI with the ЭПК tripped: the ЭПТ applies");
    rig.controls.epk = false;
    rig.controls.valve = ValvePosition::running;
    rig.controls.emergency = true;
    rig.run(dt);
    check(rig.out.ep_value < 0.0f && rig.out.emergency, "an emergency not of the handle takes the ЭПТ's demand away");
    rig.controls.emergency = false;
    {
        // A 394's VI (no controller): the demand goes as in any emergency.
        Rig v394(5.0f);
        v394.controls.ep_on = true;
        v394.controls.valve_ep = false;
        v394.controls.valve = ValvePosition::emergency;
        v394.run(dt);
        check(v394.out.ep_value < 0.0f && v394.out.emergency, "a 394's VI commands no ЭПТ");
    }
    rig.controls.ep_on = false;
    rig.controls.valve = ValvePosition::service;
    rig.run(dt);
    check(rig.out.systems == 1 && rig.out.ep_value < 0.0f && !rig.out.lamp_ep_on, "ЭПТ off: no demand, no lamps");
    // The valve cut off the pipe (the 367 or the ЭД4М's «НМ» cock, the
    // separating cock «ТМ», double traction): its handle's controller
    // commands the ЭПТ all the same (testers 2026-12-17: the cocks shut, the
    // lamps П and Т lit, the cylinders released).
    for (const bool unfed : {false, true}) {
        Rig cut(5.0f);
        cut.controls.ep_on = true;
        cut.controls.cut_off = true;
        cut.controls.unfed = unfed;
        const std::string name = unfed ? " (the 367 shut)" : " (the separating cock shut)";
        cut.controls.valve = ValvePosition::service;
        cut.run(1.0f);
        check(cut.out.ep_command == EpCommand::apply && cut.out.ep_value > 0.5f && cut.out.equalising < 0.0f && cut.out.lamp_ep_brake,
              "a valve cut off: V applies the ЭПТ" + name);
        cut.controls.valve = ValvePosition::lap_feed;
        cut.run(dt);
        check(cut.out.ep_command == EpCommand::hold && cut.out.lamp_ep_hold, "a valve cut off: IV holds the ЭПТ" + name);
        cut.controls.valve = ValvePosition::emergency;
        cut.run(dt);
        check(cut.out.ep_command == EpCommand::apply && !cut.out.emergency, "a valve cut off: VI applies the ЭПТ, the pipe not vented" + name);
        cut.controls.valve = ValvePosition::running;
        cut.run(dt);
        check(cut.out.ep_command == EpCommand::release, "a valve cut off: II releases the ЭПТ" + name);
    }
}

// A 394 has no controller (Крылов 1983, §24, §25): with the ЭПТ on its Va
// lowers the УР slowly and commands no ЭПТ; its V, IV, III none either (the
// ЭП2Д's 394 in Va filled every cylinder by the ЭПТ, testers 2026-12-13).
// The cylinders then fill only as the ВР answer the pipe. The 395's VЭ and
// V still apply it.
void ept_valve394() {
    Rig rig(5.0f);
    rig.controls.ep_on = true;
    rig.controls.valve_ep = false;
    rig.controls.valve = ValvePosition::ep_service;
    std::vector<std::uint16_t> sounds;
    for (float t = 0.0f; t < 5.0f - 1e-4f; t += dt) {
        rig.out = step_cab_brakes(rig.state, rig.controls, rig.air, rig.numbers, dt);
        if (rig.out.equalising >= 0.0f) rig.air.pipe = rig.out.equalising;
        sounds.insert(sounds.end(), rig.out.sounds.begin(), rig.out.sounds.end());
    }
    check(rig.out.systems == 3 && rig.out.ep_command == EpCommand::release && rig.out.ep_value >= 0.0f && rig.out.ep_value < 0.01f,
          "the 394 in Va, the ЭПТ on: no ЭПТ: " + std::to_string(rig.out.ep_value));
    check(rig.out.ep_own_command == EpCommand::release && rig.out.ep_own_value < 0.01f, "the 394 in Va: the car's own ЭПТ released too");
    check(rig.out.lamp_ep_on && !rig.out.lamp_ep_hold && !rig.out.lamp_ep_brake, "the 394 in Va: lamp О only");
    check(near(rig.out.ep_volts, 50.0f) && near(rig.out.ep_amps, 0.0f), "the 394 in Va: 50 V, no current");
    check(std::count(sounds.begin(), sounds.end(), std::uint16_t{134}) == 0, "the 394 in Va: no ЭПТ applying sound (134)");
    check(near(rig.out.equalising, 5.0f - 0.03f * 5.0f, 0.02f),
          "the 394 in Va still lowers the УР at 0.03 atm/s: " + std::to_string(rig.out.equalising));
    rig.controls.valve = ValvePosition::service;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::release && !rig.out.lamp_ep_brake, "the 394 in V: no ЭПТ");
    rig.controls.valve = ValvePosition::lap_feed;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::release && !rig.out.lamp_ep_hold, "the 394 in IV: no ЭПТ hold");
    rig.controls.valve = ValvePosition::lap;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::release && !rig.out.lamp_ep_hold, "the 394 in III: no ЭПТ hold");
    // The buttons, the КПТ and the train's DLL still command it, the
    // lamps and gauges as commanded.
    rig.controls.valve = ValvePosition::running;
    rig.controls.ep_apply_button = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::apply && rig.out.lamp_ep_brake && !rig.out.lamp_ep_hold, "the 394: the apply button applies, lamp Т");
    check(near(rig.out.ep_volts, 40.0f) && near(rig.out.ep_amps, 5.0f), "the 394: the apply button: 40 V, 5 A");
    rig.controls.ep_apply_button = false;
    rig.controls.ep_hold_controller = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::hold && rig.out.lamp_ep_hold && !rig.out.lamp_ep_brake, "a КПТ's hold, the handle not commanding: lamp П");
    check(near(rig.out.ep_volts, 40.0f) && near(rig.out.ep_amps, 4.0f), "a КПТ's hold: 40 V, 4 A");
    rig.controls.ep_apply_controller = true;
    rig.run(dt);
    check(rig.out.ep_command == EpCommand::apply && rig.out.lamp_ep_brake, "a КПТ's apply, the handle not commanding");
    rig.controls.ep_hold_controller = rig.controls.ep_apply_controller = false;
    rig.run(10.0f);
    check(rig.out.ep_command == EpCommand::release && rig.out.ep_value < 0.01f && near(rig.out.ep_volts, 50.0f), "let go: released, 50 V");
    // The 395 (its controller): VЭ and V apply the ЭПТ, as before.
    for (const auto position : {ValvePosition::ep_service, ValvePosition::service}) {
        Rig v395(5.0f);
        v395.controls.ep_on = true;
        v395.controls.valve = position;
        v395.run(1.0f);
        check(v395.out.ep_command == EpCommand::apply && v395.out.lamp_ep_brake && v395.out.ep_value > 0.5f,
              std::string("the 395 in ") + (position == ValvePosition::service ? "V" : "VЭ") + ": the ЭПТ applies");
    }
}

void independent() {
    // The 254 (BR_FLIPCABS 1, I first): III .. VI give 1 .. 4 atm.
    for (int s = 2; s <= 5; ++s) {
        Rig rig;
        rig.controls.independent = independent_position_of(s, true);
        rig.run(dt);
        check(near(rig.out.independent_brake, static_cast<float>(s - 1)), "254 state " + std::to_string(s));
    }
    // The 224 (BR_FLIPCABS 0): 0 .. 3 give 4 .. 1 atm, 5 is I.
    {
        Rig rig;
        rig.controls.independent = independent_position_of(0, false);
        rig.run(dt);
        check(near(rig.out.independent_brake, 4.0f), "224 state 0: 4 atm");
        rig.controls.independent = independent_position_of(3, false);
        rig.run(dt);
        check(near(rig.out.independent_brake, 1.0f), "224 state 3: 1 atm");
        check(independent_position_of(5, false) == IndependentPosition::release, "224 state 5: I");
    }
    // The higher of the 254 and its second; at most the main reservoir.
    {
        Rig rig;
        rig.controls.independent = IndependentPosition::step1;
        rig.controls.independent2 = IndependentPosition::step3;
        rig.air.main_reservoir = 2.5f;
        rig.run(dt);
        check(near(rig.out.independent_brake, 2.5f), "the higher valve, at most the main reservoir");
    }
    // II lets it off: Brakes.dll's 0.1 a step, openRTS's at once (the air
    // lets the cylinder out at its own rate).
    for (const bool books : {false, true}) {
        Rig rig;
        if (books) rig.numbers = CabBrakeNumbers::openrts();
        rig.controls.independent = IndependentPosition::step4;
        rig.run(dt);
        rig.controls.independent = IndependentPosition::running;
        rig.run(dt);
        check(books ? near(rig.out.independent_brake, 0.0f) : near(rig.out.independent_brake, 3.9f),
              std::string("254 II lets the brake off (") + (books ? "openRTS" : "Brakes.dll") + ")");
        check(!rig.out.release_train_brake, "254 II leaves the train brake");
        // I lets the engine's own train brake off: Brakes.dll only with BR_BUFERKVT.
        rig.controls.independent = IndependentPosition::release;
        rig.run(dt);
        check(near(rig.out.independent_brake, 0.0f), "254 I: the independent brake off at once");
        check(rig.out.release_train_brake == books, std::string("254 I and the train brake (") + (books ? "openRTS" : "Brakes.dll") + ")");
        rig.controls.buffer_kvt = true;
        rig.run(dt);
        check(rig.out.release_train_brake, "254 I with BR_BUFERKVT lets the train brake off");
    }
    {
        // ОТ lets the train brake off.
        Rig rig;
        rig.controls.release_train_brake = true;
        rig.run(dt);
        check(rig.out.release_train_brake, "ОТ");
    }
    {
        // The 4ВК: +0.3 atm/s to 4, -0.25 atm/s, holds.
        Rig rig;
        rig.controls.vk4 = vk4_position_of(2);
        rig.run(5.0f);
        check(near(rig.out.independent_brake, 1.5f, 0.02f), "4ВК applies 0.3 atm/s: " + std::to_string(rig.out.independent_brake));
        rig.run(20.0f);
        check(near(rig.out.independent_brake, 4.0f), "4ВК at most 4 atm");
        rig.controls.vk4 = vk4_position_of(1);
        rig.run(3.0f);
        check(near(rig.out.independent_brake, 4.0f), "4ВК holds");
        rig.controls.vk4 = vk4_position_of(0);
        rig.run(4.0f);
        check(near(rig.out.independent_brake, 3.0f, 0.02f), "4ВК lets off 0.25 atm/s");
    }
    {
        // No valve given (its cock shut, the 367 off: trainplugin's
        // cab_brake_controls): the independent brake stays where it was, the
        // engine's train brake not let off (testers 2026-12-23: with the
        // ВЛ10's lock off its 254 released and applied).
        for (const bool books : {false, true}) {
            Rig rig;
            if (books) rig.numbers = CabBrakeNumbers::openrts();
            rig.controls.independent = IndependentPosition::step4;
            rig.run(dt);
            rig.controls.independent.reset();
            rig.run(10.0f);
            check(near(rig.out.independent_brake, 4.0f) && !rig.out.release_train_brake,
                  std::string("no valve: the independent brake held (") + (books ? "openRTS" : "Brakes.dll") + ")");
            Rig cold;
            if (books) cold.numbers = CabBrakeNumbers::openrts();
            cold.air.independent = 0.0f;
            cold.controls.independent.reset();
            cold.run(5.0f);
            check(near(cold.out.independent_brake, 0.0f), "no valve from the start: the independent brake as the air has it");
        }
    }
}

void gauges() {
    for (const bool books : {false, true}) {
        Rig rig;
        if (books) rig.numbers = CabBrakeNumbers::openrts();
        rig.run(dt);
        rig.air.cylinder = 3.5f;
        rig.air.pipe = 3.5f;
        rig.run(1.0f);
        if (books) {
            check(near(rig.out.gauge_cylinder, 3.5f) && near(rig.out.gauge_pipe, 3.5f), "openRTS: the gauges show the air");
        } else {
            check(near(rig.out.gauge_cylinder, 1.0f, 0.04f), "Brakes.dll: the ТЦ needle 1 atm/s: " + std::to_string(rig.out.gauge_cylinder));
            check(near(rig.out.gauge_pipe, 4.8f, 0.04f),
                  "Brakes.dll: the ТМ needle in II without wagons falls 0.2 atm/s: " + std::to_string(rig.out.gauge_pipe));
            // 1 atm/s to 3.0, then 0.2 atm/s within 0.5 of it: 5.5 s.
            rig.run(4.0f);
            check(rig.out.gauge_cylinder < 3.45f, "Brakes.dll: the ТЦ needle slow near the pressure");
            rig.run(0.6f);
            check(near(rig.out.gauge_cylinder, 3.5f, 0.01f), "Brakes.dll: the ТЦ needle gets there");
        }
        check(near(rig.out.gauge_main_reservoir, 8.5f), "the ГР gauge");
    }
    {
        // The 418: the pipe falling without the ЭПТ until the brake answers.
        Rig rig;
        rig.controls.sensor418 = true;
        rig.run(dt);
        for (int i = 0; i < 18; ++i) {
            rig.air.pipe -= 0.5f * dt;
            rig.run(dt);
        }
        check(rig.out.lamp_pipe, "418: lamp ТМ after 0.5 s of the pipe falling");
        rig.air.cylinder = 0.5f;
        rig.run(dt);
        check(!rig.out.lamp_pipe, "418: out once the cylinder is over 0.3");
    }
    {
        // The 418 by the distributor's channels (the realistic air; the
        // testers' request 2026-11-20): its ДДР, an application's additional
        // discharge, with the ДТЦ closed (the ТЦ channel under 0.5) lights
        // the lamp and holds it until the channel is over 0.5.
        const auto rig418 = [] {
            Rig rig;
            rig.controls.sensor418 = true;
            rig.air.distributor_known = true;
            rig.air.sensor418_fitted = true;
            rig.run(dt);
            return rig;
        };
        {
            // A 292's locomotive (the ЭП1's; testers 2026-11-20): no 418.
            Rig rig = rig418();
            rig.air.sensor418_fitted = false;
            rig.air.distributor_discharge = true;
            rig.run(dt);
            check(!rig.out.lamp_pipe, "418: none without a 483 on the locomotive");
        }
        {
            // The ЭПТ switched on (RTS's; testers 2026-12-03, a ВЛ10 with the
            // ЭПТ): no lamp; switched off, the 418 works again.
            Rig rig = rig418();
            rig.controls.ep_on = true;
            rig.air.distributor_discharge = true;
            rig.run(dt);
            check(!rig.out.lamp_pipe, "418: no lamp with the ЭПТ switched on");
            rig.controls.ep_on = false;
            rig.run(dt);
            check(rig.out.lamp_pipe, "418: the ЭПТ switched off, the ДДР lights it again");
        }
        {
            // The ЭПТ reported on for an engine without it (testers
            // 2026-12-09, a freight ВЛ10у): none to keep the 418 out.
            Rig rig = rig418();
            rig.controls.ep_on = true;
            rig.air.ep_fitted = false;
            rig.air.distributor_discharge = true;
            rig.run(dt);
            check(rig.out.lamp_pipe, "418: the ЭПТ reported on without the ЭПТ, the ДДР lights it");
            rig.air.distributor_discharge = false;
            rig.air.other_sections_418 = true;
            rig.state.sensor418 = false;
            rig.run(dt);
            check(rig.out.lamp_pipe, "418: another section's too, without the ЭПТ");
        }
        {
            // Another section's 418 (testers 2026-12-05: a ВЛ80с's Т07 fired
            // the rear section's only): the one lamp in the working cab,
            // but for the ЭПТ switched on; out with that section's.
            Rig rig = rig418();
            rig.air.other_sections_418 = true;
            rig.run(dt);
            check(rig.out.lamp_pipe, "418: another section's lights the cab's lamp");
            rig.controls.ep_on = true;
            rig.run(dt);
            check(!rig.out.lamp_pipe, "418: another section's, no lamp with the ЭПТ switched on");
            rig.controls.ep_on = false;
            rig.air.other_sections_418 = false;
            rig.run(dt);
            check(!rig.out.lamp_pipe, "418: out with the other section's");
        }
        {
            // A service application: a flash.
            Rig rig = rig418();
            rig.air.distributor_discharge = true;
            rig.run(dt);
            check(rig.out.lamp_pipe, "418: the ДДР with the ДТЦ closed lights it");
            rig.air.distributor_discharge = false;
            rig.air.distributor_channel = 0.3f;
            rig.run(dt);
            check(rig.out.lamp_pipe, "418: held while the ТЦ channel is under the ДТЦ");
            rig.air.distributor_channel = 0.6f;
            rig.run(dt);
            check(!rig.out.lamp_pipe, "418: out once the ТЦ channel opens the ДТЦ");
        }
        {
            // The channel held short of the ДТЦ (a leak braking nothing
            // further): the lamp stays. A break fills it (testers): out then,
            // as a service application.
            Rig rig = rig418();
            rig.air.distributor_discharge = true;
            rig.run(dt);
            rig.air.distributor_discharge = false;
            rig.air.distributor_channel = 0.2f;
            rig.run(5.0f);
            check(rig.out.lamp_pipe, "418: the channel short of the ДТЦ keeps it lit");
        }
        {
            // The train braked, the engine's own brake let off (the 254):
            // its cylinder 0, the distributor's channel full, the lamp out.
            Rig rig = rig418();
            rig.air.distributor_discharge = true;
            rig.run(dt);
            rig.air.distributor_discharge = false;
            rig.air.distributor_channel = 1.5f;
            rig.air.cylinder = 0.0f;
            rig.run(dt);
            check(!rig.out.lamp_pipe, "418: out by the distributor's channel, the engine's cylinder released");
        }
        {
            // An overcharge going (a slow fall, no application): nothing; nor
            // a fast fall without an application, nor a release.
            Rig rig = rig418();
            for (int i = 0; i < 40; ++i) {
                rig.air.pipe -= 0.5f * dt;
                rig.run(dt);
            }
            check(!rig.out.lamp_pipe, "418: no additional discharge, no lamp");
        }
    }
}

void positions() {
    check(valve_position_of(0, true) == ValvePosition::charge, "395 FLIPCABS 1: 0 is I");
    check(valve_position_of(6, true) == ValvePosition::emergency, "395 FLIPCABS 1: 6 is VI");
    check(valve_position_of(0, false) == ValvePosition::emergency, "130 FLIPCABS 0: 0 is VI");
    check(valve_position_of(6, false) == ValvePosition::charge, "130 FLIPCABS 0: 6 is I");
    check(!valve_position_of(7, true) && !valve_position_of(-1, false), "395 out of range");
    check(independent_position_of(0, true) == IndependentPosition::release, "254 FLIPCABS 1: 0 is I");
    check(independent_position_of(4, false) == IndependentPosition::running, "224 FLIPCABS 0: 4 is II");
    check(!vk4_position_of(3), "4ВК out of range");
}

} // namespace

// The air sounds as Brakes.dll posts them (§10, "Its air sounds"): each on
// as its condition starts, off as it ends, once; the 31xx codes with
// BR_130MODE; the ТМ needle's fall by the handle and the wagons.
void sounds() {
    const auto heard = [](const std::vector<std::uint16_t>& all, const std::uint16_t code) {
        return std::count(all.begin(), all.end(), code);
    };
    Rig rig(5.0f);
    rig.ep_supply = 5.0f;
    rig.controls.charging = 5.1f;
    rig.controls.ep_on = true;
    std::vector<std::uint16_t> all;
    const auto run = [&](const float seconds) {
        for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
            rig.step();
            all.insert(all.end(), rig.out.sounds.begin(), rig.out.sounds.end());
        }
    };
    // II, the pipe at the charge: 132 once.
    run(1.0f);
    check(heard(all, 132) == 1 && heard(all, 133) == 0, "II at the charge: 132 once");
    {
        // An ЭПТ step, then its power off: the release sounds (122, then
        // 123 once let out; testers 2026-12-01: the ЭД9М's was silent).
        Rig ep(5.0f);
        ep.ep_supply = 5.0f;
        ep.controls.ep_on = true;
        ep.controls.ep_apply_button = true;
        std::vector<std::uint16_t> heard_ep;
        const auto ep_run = [&](const float seconds) {
            for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
                ep.step();
                heard_ep.insert(heard_ep.end(), ep.out.sounds.begin(), ep.out.sounds.end());
            }
        };
        ep_run(2.0f);
        ep.controls.ep_apply_button = false;
        ep.controls.valve = ValvePosition::lap_feed;
        ep_run(0.5f);
        heard_ep.clear();
        ep.controls.ep_on = false;
        ep_run(10.0f);
        check(heard(heard_ep, 122) == 1 && heard(heard_ep, 123) == 1, "ЭПТ power off after a step: its release sounds, then stops");
    }
    // II feeding a steady pipe at the charge (making up the train's leaks):
    // no loud feed, the quiet 132 alone.
    rig.air.valve_feed = 0.3f;
    run(1.0f);
    check(heard(all, 126) == 0, "II making up leaks at the charge: no 126");
    // II feeding the pipe while it rises: 126, then 127 once it stops.
    for (int k = 0; k < 10; ++k) {
        rig.air.pipe += 0.01f;
        run(0.1f);
    }
    rig.air.valve_feed = 0.0f;
    run(0.5f);
    check(heard(all, 126) == 1 && heard(all, 127) == 1, "II feeding a rising pipe: 126 then 127");
    // V: 133 and 128 (the pipe venting), the ЭПТ applying 134; III: 129, 135.
    rig.controls.valve = ValvePosition::service;
    run(1.0f);
    check(heard(all, 133) == 1 && heard(all, 128) == 1 && heard(all, 134) == 1, "V: 133, 128, the ЭПТ's 134");
    rig.controls.valve = ValvePosition::lap;
    run(1.0f);
    check(heard(all, 129) == 1 && heard(all, 135) == 1, "III: 129, 135");
    // The pipe vented at the engine with air in it: 130; empty: 131.
    rig.controls.emergency = true;
    run(0.2f);
    rig.air.pipe = 0.05f;
    run(0.2f);
    check(heard(all, 130) == 1 && heard(all, 131) == 1, "the pipe vented: 130, then 131 once empty");
    // The УР's own discharge (testers 2026-12-10): V's 128 and VI's 130 as
    // long as the УР goes down to nothing, the valve cut off the pipe (its
    // cock shut, double traction) and the pipe empty; VI's УР 5 to 0 in
    // some 42 s with the books' numbers.
    for (const auto position : {ValvePosition::service, ValvePosition::emergency}) {
        Rig cut(5.0f);
        cut.numbers = CabBrakeNumbers::openrts();
        cut.controls.cut_off = true;
        cut.air.pipe = 0.0f;
        std::vector<std::uint16_t> got;
        const auto go = [&](const float seconds) {
            for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
                cut.out = step_cab_brakes(cut.state, cut.controls, cut.air, cut.numbers, dt);
                got.insert(got.end(), cut.out.sounds.begin(), cut.out.sounds.end());
            }
        };
        go(0.5f);
        cut.controls.valve = position;
        const bool vi = position == ValvePosition::emergency;
        const std::uint16_t on = vi ? 130 : 128;
        const char* name = vi ? "VI" : "V";
        go(vi ? 30.0f : 15.0f);
        check(heard(got, on) == 1 && heard(got, on + 1) == 0 && cut.out.equalising_kept > 0.5f,
              std::string(name) + " cut off the pipe: its sound while the УР goes down (" + std::to_string(cut.out.equalising_kept) + ")");
        go(vi ? 15.0f : 10.0f);
        check(heard(got, on + 1) == 1 && cut.out.equalising_kept == 0.0f,
              std::string(name) + " cut off the pipe: its sound over with the УР empty (" + std::to_string(cut.out.equalising_kept) + ")");
        if (vi) {
            Rig empty(5.0f);
            empty.numbers = CabBrakeNumbers::openrts();
            empty.controls.valve = ValvePosition::emergency;
            empty.run(40.0f);
            const float at40 = empty.out.equalising_kept;
            empty.run(4.0f);
            check(at40 > 0.0f && at40 < 0.5f && empty.out.equalising_kept == 0.0f,
                  "VI (books): the УР 5 to 0 in 40-45 s (" + std::to_string(at40) + " at 40 s)");
        }
    }
    // openRTS's САУТ braking in II: the V sound while it vents, off after.
    {
        Rig saut(5.0f);
        saut.controls.charging = 5.1f;
        std::vector<std::uint16_t> heard_saut;
        const auto step = [&](const float seconds) {
            for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
                saut.out = step_cab_brakes(saut.state, saut.controls, saut.air, saut.numbers, dt);
                heard_saut.insert(heard_saut.end(), saut.out.sounds.begin(), saut.out.sounds.end());
            }
        };
        step(0.5f);
        saut.controls.saut_venting = true;
        step(0.5f);
        check(heard(heard_saut, 128) == 1 && heard(heard_saut, 129) == 0, "САУТ venting in II: 128");
        saut.controls.saut_venting = false;
        step(0.5f);
        check(heard(heard_saut, 129) == 1, "САУТ venting over: 129");
    }
    // BR_130MODE: the 31xx codes.
    Rig mode(5.0f);
    mode.controls.charging = 5.1f;
    mode.controls.sounds_130 = true;
    mode.out = step_cab_brakes(mode.state, mode.controls, mode.air, mode.numbers, dt);
    check(heard(mode.out.sounds, 3132) == 1, "BR_130MODE: 3132");
    // The ТМ needle: in III at 1 atm/s; in II 0.2 + 0.012 a wagon.
    Rig lap(5.0f);
    lap.controls.valve = ValvePosition::lap;
    lap.run(0.1f);
    lap.air.pipe = 3.0f;
    lap.run(1.0f);
    check(near(lap.out.gauge_pipe, 4.0f, 0.05f), "the ТМ needle in III: 1 atm/s down");
    Rig running(5.0f);
    running.controls.wagons = 50;
    running.run(0.1f);
    running.air.pipe = 3.0f;
    running.run(1.0f);
    check(near(running.out.gauge_pipe, 5.0f - 0.8f, 0.05f), "the ТМ needle in II, 50 wagons: 0.2 + 0.6 atm/s");
}

// The 334 (the ЭР2's and ЭР9's valve): 0
// emergency, 1 braking (with the ЭПТ: the ЭПТ alone, the pipe held), 2 lap
// holding the ЭПТ, 3 train holding it, 4 and 5 train and charge, the УР to
// the charging pressure at 0.5 atm/s either way.
void valve334() {
    {
        Rig rig(3.0f);
        rig.controls.valve334 = 4;
        rig.run(2.0f, true);
        check(near(rig.out.equalising, 4.0f, 0.02f), "334 train: the УР up 0.5 atm/s: " + std::to_string(rig.out.equalising));
        rig.run(10.0f, true);
        check(near(rig.out.equalising, 4.9f, 0.02f), "334 train: the УР to the charge: " + std::to_string(rig.out.equalising));
        rig.state.valve.equalising = 6.0f;
        rig.run(1.0f);
        check(near(rig.out.equalising, 5.5f, 0.02f), "334 train: an overcharge down 0.5 atm/s: " + std::to_string(rig.out.equalising));
        check(rig.out.feed && !rig.out.emergency && !rig.out.braking, "334 train: the pipe fed");
        // The pipe overcharged at 5.0: fast to 0.1 over it (5.1 in 0.8 s),
        // then the stabiliser's 0.01 atm/s.
        rig.air.pipe = 5.0f;
        rig.run(2.0f);
        check(near(rig.out.equalising, 5.088f, 0.01f), "334 train: an overcharge at the pipe comes off slowly: " + std::to_string(rig.out.equalising));
    }
    {
        Rig rig(5.0f);
        rig.controls.valve334 = 1;
        rig.run(2.0f, true);
        check(near(rig.out.equalising, 4.56f) && rig.out.braking, "334 braking, no ЭПТ: the УР down 0.22 atm/s: " + std::to_string(rig.out.equalising));
        Rig ep(5.0f);
        ep.controls.valve334 = 1;
        ep.controls.ep_on = true;
        ep.run(2.0f, true);
        check(near(ep.out.equalising, 5.0f) && ep.out.ep_command == EpCommand::apply && ep.out.lamp_ep_brake,
              "334 braking with the ЭПТ: the ЭПТ applies, the pipe held");
        ep.controls.valve334 = 2;
        ep.run(1.0f, true);
        check(ep.out.ep_command == EpCommand::hold && !ep.out.feed && ep.out.lamp_ep_hold, "334 lap: the ЭПТ held, no feed");
        ep.controls.valve334 = 3;
        ep.run(1.0f, true);
        check(ep.out.ep_command == EpCommand::hold && ep.out.feed, "334 at 3: train, the ЭПТ held");
        ep.controls.valve334 = 4;
        ep.run(1.0f, true);
        check(ep.out.ep_command == EpCommand::release, "334 at 4: the ЭПТ released");
    }
    {
        Rig rig(5.0f);
        rig.controls.valve334 = 0;
        rig.run(1.0f);
        check(rig.out.emergency && near(rig.out.equalising, 4.6f), "334 at 0: emergency");
    }
    {
        // I: the УР up to the main reservoir as the 395's I, the pipe fed
        // through the relay valve.
        Rig rig(5.0f);
        rig.controls.valve334 = 5;
        rig.run(3.0f, true);
        check(rig.out.equalising > 5.3f && rig.out.feed && !rig.out.direct && !rig.out.emergency && !rig.out.braking,
              "334 at 5 (I): the УР up to the main reservoir: " + std::to_string(rig.out.equalising));
        rig.run(60.0f, true);
        check(near(rig.out.equalising, 8.5f, 0.05f), "334 at 5 (I): the УР at the main reservoir: " + std::to_string(rig.out.equalising));
    }
}

// The books': the УР from empty to 5 in II in 30-40 s whatever the main
// reservoir holds (testers 2026-12-05: "30-40 s, from 0 to 5"; it took
// 20-30, 20 at a high MR).
void ur_from_empty() {
    const auto fill = [](const float charge, const float main_reservoir, const float to) {
        Rig rig(0.0f);
        rig.numbers = CabBrakeNumbers::openrts();
        rig.controls.charging = charge;
        rig.air.main_reservoir = main_reservoir;
        float t = 0.0f;
        while (rig.state.valve.equalising < to && t < 300.0f) {
            rig.run(dt);
            t += dt;
        }
        return t;
    };
    for (const float charge : {5.0f, 5.2f})
        for (const float mr : {6.0f, 7.5f, 9.0f}) {
            const float to = charge > 5.1f ? 5.0f : 4.95f;
            const float t = fill(charge, mr, to);
            check(t >= 30.0f && t <= 40.0f, "II (books): the УР from empty to 5 in 30-40 s: " + std::to_string(t) + " s at charge " +
                                                std::to_string(charge) + ", MR " + std::to_string(mr));
        }
}

// The УР's own leaks by the brakes' condition (testers 2026-12-11): its
// norm at 5, at most 0.1 atm in 3 min measured in IV; 0.3 at 1, linear;
// 0.07 .. 0.02 at 6 .. 9, none at 10 and "off". Made up in I and II.
void equalising_leaks() {
    check(near(Train::equalising_leak(5), 0.1f / 3.0f, 1e-4f), "the УР's leak at 5: 0.1 atm in 3 min");
    check(near(Train::equalising_leak(1), 0.3f / 3.0f, 1e-4f), "the УР's leak at 1: 0.3 atm in 3 min");
    check(near(Train::equalising_leak(3), 0.2f / 3.0f, 1e-4f), "the УР's leak at 3: 0.2 atm in 3 min");
    check(near(Train::equalising_leak(6), 0.07f / 3.0f, 1e-4f) && near(Train::equalising_leak(7), 0.05f / 3.0f, 1e-4f) &&
              near(Train::equalising_leak(8), 0.03f / 3.0f, 1e-4f) && near(Train::equalising_leak(9), 0.02f / 3.0f, 1e-4f),
          "the УР's leak at 6 .. 9: 0.07, 0.05, 0.03, 0.02 atm in 3 min");
    check(Train::equalising_leak(10) == 0.0f, "no УР leak at 10");
    check(Train::equalising_leak(0) == 0.0f, "no УР leak with the condition off");
    for (const int condition : {5, 1}) {
        for (const auto position : {ValvePosition::lap_feed, ValvePosition::lap, ValvePosition::running}) {
            Rig rig(5.0f);
            rig.numbers = CabBrakeNumbers::openrts();
            rig.controls.charging = 5.0f;
            rig.controls.valve = position;
            rig.air.equalising_leak = Train::equalising_leak(condition);
            rig.run(180.0f);
            const float lost = 5.0f - rig.state.valve.equalising;
            const bool fed = position == ValvePosition::running;
            const float low = fed ? -0.01f : condition == 5 ? 0.09f : 0.27f;
            const float high = fed ? 0.01f : condition == 5 ? 0.105f : 0.31f;
            check(lost >= low && lost <= high, "the УР's leak in 3 min at condition " + std::to_string(condition) + ", position " +
                                                   std::to_string(static_cast<int>(position)) + ": " + std::to_string(lost));
        }
    }
}

// The ЭПТ's sounds go by the air in the car's cylinder, not by its command
// alone (testers 2026-12-21: the ЭР9Т from cold, the pipe, the ЗР and the
// cylinders empty, the cocks and the 367 shut, sounded its apply and release
// at every move of the handle; RTS's does not).
void ept_sounds_by_air() {
    const auto heard = [](const std::vector<std::uint16_t>& all, const std::uint16_t code) {
        return std::count(all.begin(), all.end(), code);
    };
    for (const bool mu : {false, true}) {
        for (const bool cut : {false, true}) {
            for (const float supply : {0.0f, 5.0f}) {
                Rig rig(supply > 0.0f ? 5.0f : 0.0f);
                rig.air = {.pipe = supply > 0.0f ? 5.0f : 0.0f, .main_reservoir = supply > 0.0f ? 8.5f : 0.0f};
                rig.ep_supply = supply;
                rig.controls.ep_on = true;
                rig.controls.multiple_unit = mu;
                rig.controls.cut_off = rig.controls.unfed = cut;
                std::vector<std::uint16_t> got;
                const auto go = [&](const float seconds) {
                    for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
                        rig.step();
                        got.insert(got.end(), rig.out.sounds.begin(), rig.out.sounds.end());
                    }
                };
                go(0.5f);
                const std::string what = std::string(mu ? "BR_MODE 1, " : "") + (cut ? "the valve cut off, " : "") +
                                         (supply > 0.0f ? "with air" : "no air");
                // VI, II, V, IV, II: the ЭПТ commanded all the same (its lamps,
                // the line's apply), the cocks being pneumatic (2026-12-17).
                rig.controls.valve = ValvePosition::emergency;
                go(6.0f);
                check(rig.out.ep_command == EpCommand::apply && rig.out.lamp_ep_brake, what + ": VI applies the ЭПТ");
                rig.controls.valve = ValvePosition::running;
                go(8.0f);
                rig.controls.valve = ValvePosition::service;
                go(2.0f);
                rig.controls.valve = ValvePosition::lap_feed;
                go(1.0f);
                rig.controls.valve = ValvePosition::running;
                go(8.0f);
                if (supply > 0.0f) {
                    // The cylinders filling from the ЗР and let out: each sound
                    // on and off twice (VI to 4.3, then V's step).
                    check(heard(got, 134) == 2 && heard(got, 135) == 2 && heard(got, 122) == 2 && heard(got, 123) == 2,
                          what + ": the ЭПТ's apply and release sound twice each");
                } else {
                    check(heard(got, 134) + heard(got, 135) + heard(got, 122) + heard(got, 123) == 0,
                          what + ": not a sound of the ЭПТ");
                }
            }
        }
    }
    {
        // The cylinder as the realistic air's 305 has it: up to its ЗР's 3.8
        // only, and let out slower than the ЭПТ's level falls (0.3 atm/s
        // against 0.65): the apply stops as the cylinder stands, before the
        // level's 4.3; the release lasts until the cylinder is let out.
        Rig rig(5.0f);
        rig.controls.ep_on = true;
        std::vector<std::uint16_t> got;
        float t_off = -1.0f, t_now = 0.0f;
        const auto go = [&](const float seconds) {
            for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
                rig.out = step_cab_brakes(rig.state, rig.controls, rig.air, rig.numbers, dt);
                const float target = (std::min)(rig.state.valve.ep_target, 3.8f);
                if (rig.air.cylinder < target) rig.air.cylinder = (std::min)(rig.air.cylinder + 1.0f * dt, target);
                else rig.air.cylinder = (std::max)(rig.air.cylinder - 0.3f * dt, target);
                for (const auto code : rig.out.sounds)
                    if (code == 135) t_off = t_now;
                got.insert(got.end(), rig.out.sounds.begin(), rig.out.sounds.end());
                t_now += dt;
            }
        };
        go(0.5f);
        rig.controls.valve = ValvePosition::service;
        go(6.0f);
        check(heard(got, 134) == 1 && heard(got, 135) == 1 && t_off > 0.5f + 3.6f && t_off < 0.5f + 4.25f,
              "the ЭПТ's apply sound stops as the cylinder stands at its ЗР's: " + std::to_string(t_off - 0.5f) + " s");
        rig.controls.valve = ValvePosition::running;
        go(8.0f); // the level is out in 6.6 s, the cylinder at 1.4 still
        check(heard(got, 122) == 1 && heard(got, 123) == 0 && rig.air.cylinder > 1.0f,
              "the ЭПТ's release sounds while the cylinder lets out, after its level: " + std::to_string(rig.air.cylinder));
        go(6.0f);
        check(heard(got, 123) == 1 && rig.air.cylinder < 0.05f, "... and stops once it is out");
    }
    // The engine's cylinder let off under the ЭПТ (the ОТ button, the 254's
    // I) while the train goes on braking: the sounds go by the engine's ЭВР's
    // chamber (the realistic air's), which fills from its ЗР all the same
    // (testers 2026-12-23, the ЭП2К: the hiss stopped with the cylinder).
    // With no air in the ЗР the chamber stays empty and nothing sounds.
    for (const float supply : {0.0f, 3.8f}) {
        Rig rig(5.0f);
        rig.controls.ep_on = true;
        rig.controls.release_train_brake = true;
        rig.air.ep_chamber = 0.0f;
        std::vector<std::uint16_t> got;
        const auto go = [&](const float seconds) {
            for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
                rig.out = step_cab_brakes(rig.state, rig.controls, rig.air, rig.numbers, dt);
                // The chamber after the ЭПТ's level, no higher than its ЗР
                // lets it: up some 1 atm/s, down by its release valve.
                const float target = (std::min)(rig.state.valve.ep_target, supply);
                if (rig.air.ep_chamber < target) rig.air.ep_chamber = (std::min)(rig.air.ep_chamber + 1.0f * dt, target);
                else rig.air.ep_chamber = (std::max)(rig.air.ep_chamber - 0.5f * dt, target);
                rig.air.cylinder = 0.0f; // held let off
                got.insert(got.end(), rig.out.sounds.begin(), rig.out.sounds.end());
            }
        };
        go(0.5f);
        rig.controls.valve = ValvePosition::service;
        go(6.0f);
        const bool applied = heard(got, 134) == (supply > 0.0f ? 1 : 0) && heard(got, 135) == heard(got, 134);
        rig.controls.valve = ValvePosition::running;
        go(12.0f);
        if (supply > 0.0f) {
            check(applied, "the cylinder let off: the ЭПТ's apply sounds by its ЭВР's chamber");
            check(heard(got, 122) == 1 && heard(got, 123) == 1 && rig.air.ep_chamber < 0.05f,
                  "the cylinder let off: the ЭПТ's release sounds by its ЭВР's chamber, until it is out");
        } else {
            check(heard(got, 134) + heard(got, 135) + heard(got, 122) + heard(got, 123) == 0,
                  "the cylinder let off, no air in the ЗР: not a sound of the ЭПТ");
        }
    }
}

int main() {
    equalising_leaks();
    ur_from_empty();
    valve();
    sounds();
    ept_sounds_by_air();
    ept();
    ept_valve394();
    independent();
    gauges();
    positions();
    valve334();
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "cab brakes: all checks passed\n";
    return 0;
}
