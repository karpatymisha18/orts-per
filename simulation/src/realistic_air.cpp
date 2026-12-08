#include "realistic_air.hpp"

#include <openrts/simulation/auto_mode.hpp>

#include <algorithm>
#include <iterator>
#include <cmath>
#include <iostream>
#include <mutex>
#include <set>

namespace openrts::simulation::detail {

namespace {

// Volumes, m³. The pipe is 1¼" (32 mm bore, 0.8 l per metre of car).
constexpr float pipe_area = 0.0008f;
// The pipe between two cars' centres as a line with the air's inertia and
// the pipe's friction (2026-11-17): the flow q between them changes as
//   dq/dt = (Δp - R·q) / I,   I = L / (c²·A),   R = r·L,
// L the distance between the centres. A change runs down the pipe no
// faster than sound (a closed end reflects it), and the friction spreads
// it; the distributors' quick service carries the brake wave on. Until
// then the flow was q = k·V·Δp (k = 200 1/s) alone: no front, a 16-car
// train's tail braked 0.25 s after its head (1366 m/s), a 100-car freight
// train's tail never released in II.
// Since 2026-12-04 (the testers' note on an open end cock) the friction is
// R·q plus a turbulent part (below); with it a 100-car loaded freight train
// with ВР 483 (openrts-train-check --charge, docs/train.md): full service
// fills the first car's cylinder to 90 % in 18.6 s and the last's in 45.0 s
// (Крылов, table 9: 18 and 48 s to 0.35 MPa; 46.8 with r 0.025 alone); II
// releases the last in 42.4 s (60 s; 40.9); its pipe charges from empty in
// II to 4.5 at the tail in 653 s (614; 516). Its service brake wave is
// about 385 m/s (Крылов: 270), a 16-car passenger train's about 550 (120):
// a stiffer pipe that slowed it would leave a long freight train uncharged
// for half an hour.
constexpr float sound_speed = 330.0f;      // m/s
constexpr float pipe_resistance = 0.006f;  // atm·s/m³ per metre of pipe (0.025 till 2026-12-04)
// The pipe's turbulent friction (2026-12-04): Darcy's Δp = f·(L/D)·ρv²/2,
// D 32 mm, the air's density by its pressure: Δp = k·L·q·|q| / p (q
// m³·atm/s, p absolute atm); k 4.0 is f 0.014, a smooth pipe at the flows
// here (Re about 3·10⁵). Small at a service application's or a release's
// flows, it chokes the large ones: with the trailing section's end cock
// open the leading section stays at 2.8 and the trailing one falls to 1.1
// in 0.8 s (the testers: 2.5-3.8 and 0.15-1.5); with a long train's tail
// cock open the pipe empties from the tail and the fall comes on to the
// head over seconds. With R alone (0.025) the pipe passed any flow, and an
// open end emptied the whole train with the locomotive's pipe.
constexpr float pipe_turbulence = 4.0f;    // atm²·s²/m⁶ per metre of pipe
constexpr float max_substep = 1.0f / 600.0f; // s
// The emergency front, m/s, by the distributor of the car it reaches: a
// train of 483s 290, of 292s 190 (Крылов, table 9 and §31; the length over
// the time from the handle in VI to the last car's cylinder filling, 300
// and 200 in openrts-train-check). 280 for every car until 2026-12-04.
float emergency_wave_speed(const DistributorKind kind) { return kind == DistributorKind::vr483 ? 290.0f : 190.0f; }
// A 292's emergency accelerator: it vents its car's pipe as 60 1/s × the
// pipe's volume × its pressure (until 2026-12-04 an open end cock too).
constexpr float open_end_rate = 60.0f;     // 1/s
constexpr float accelerator_time = 3.0f;    // s an emergency accelerator vents the pipe
// The accelerator chamber (testers' note 2026-12-06 on the 242, Мартынов):
// fed from the pipe through a 0.4 mm hole, it lags a falling pipe by the
// fall's rate times accelerator_chamber_time; 0.5 atm of lag opens the
// accelerator (a steady fall of more than about 0.8 atm/s, the book's), it
// closes once the lag is under 0.1 (at most accelerator_most_time open).
// A service application's 0.1 .. 0.3 atm/s lags 0.06 .. 0.2.
constexpr float accelerator_chamber_time = 0.6f; // s
constexpr float accelerator_open_gap = 0.5f;     // atm
constexpr float accelerator_close_gap = 0.1f;    // atm
constexpr float accelerator_least_time = 0.5f;   // s open at least
// It fires only with the pipe under this, atm: an overcharge let out after
// I falls fast to the charge and no lower (a ВЛ10's sections, 8.7 to 5.1 in
// a second, went into emergency); an emergency's fall always passes it.
constexpr float accelerator_below = 4.5f;
constexpr float accelerator_most_time = 10.0f;   // s
// A 483 in emergency (no accelerator of its own): its discharge of the pipe
// beside it, 0.5 atm at 5 atm/s, the front carried on as by the others
// (testers 2026-12-04: with the trailing section's end cock open the
// leading section's pipe fell to nothing with the rest, its accelerator
// venting it for 3 s; the 483's additional discharge is about 0.05 MPa,
// Асадченко).
constexpr float discharge_483 = 0.5f;      // atm
constexpr float discharge_483_rate = 5.0f; // atm/s

// An open end cock to the atmosphere (testers' note 2026-12-04): the 190's
// bore, 33 mm, discharge coefficient 0.7 (Асадченко; the note's 0.6..1.0),
// as an orifice: choked while the pipe stands above 0.89 atm (the critical
// ratio 0.528 for air), the subcritical flow below. m³·atm/s, the air as the
// volume it takes at 1 atm and 20 °C: 0.74 at 5.3 atm (0.89 kg/s). Until
// then 60 1/s × the car's pipe volume × the pressure, five times as much on
// a 15 m car and more on a longer one.
float end_cock_flow(const float pipe) {
    const float up = pipe + 1.0f; // absolute, atm
    if (up <= 1.0f) return 0.0f;
    const float r = 1.0f / up;
    constexpr float critical = 0.5283f;
    if (r <= critical) return 0.11892f * up;
    // Cd·A·p_atm/ρ_atm · sqrt(2γ/((γ−1)RT)), γ 1.4, R 287.05, T 293.15 K.
    const float f = std::pow(r, 1.0f / 0.7f) - std::pow(r, 1.2f / 0.7f);
    return 0.45951f * up * std::sqrt((std::max)(f, 0.0f));
}
// The 395 relay at the locomotive: flow from the main reservoir (or to the
// atmosphere) towards the equalising reservoir, l·atm/s, with its capacity.
// The 395's relay (its equalising piston) is stiff: a small difference
// opens its feed or exhaust valve wide, so the pipe at the engine stands by
// the УР within seconds and the train's charging is the pipe's flow and the
// distributors' (2026-11-13: at 0.02 m³/(s·atm) the ЭД9М's pipe lagged its
// УР by 2 atm while charging and took minutes).
// 0.40 till 2026-12-05: against a long train's open tail cock (Т07) the
// head's pipe then stood 0.12 below the УР with 60 wagons when the cock
// shut after 10 s (testers: it falls 0.22-0.23 and stays there while the
// cock is open). At 0.25: 0.17 after 7 s, 0.19-0.20 after 10 s, 0.27 if
// left open; the locomotive's 483 starts and its 418 lights the surer.
// The charge, the service and release waves move by a few per cent; a
// 60-car train's head pipe charges from empty to 4.5 in 14 s, not 2.
constexpr float relay_gain = 0.25f;        // m³/(s·atm)
// Its feed at most (0.150 till 2026-12-04): what holds the leading section
// at 2.8 with the trailing one's end cock open (the testers' 2.5-3.8; with
// 0.150 it fell to 1.7). No universal curve of the 394's feed is known (the
// testers' note): this is the one measure fitted.
constexpr float relay_feed = 0.250f;       // m³·atm/s
constexpr float relay_vent = 0.080f;
// I: the 395's wide channel from the main reservoir straight into the pipe,
// past the relay (Крылов, «Автоматические тормоза подвижного состава»,
// 1983, the 395 in I): the pipe at the engine runs ahead of the УР, the
// faster the less pipe there is to fill (testers 2026-11-19: on the ЭП1 and
// the ЭД4М the pipe rose with the УР, the relay holding it there).
// v0.28.1 gave it 600 l/(s·atm) and 500 l·atm/s: the pipe at the engine
// leapt to the main reservoir's pressure even with 60 cars behind (testers:
// the longer the train, the slower the pipe reaches it). At 80 / 80 a lone
// engine's pipe is at the main reservoir in about a second, 10 cars' runs
// 0.3 .. 0.8 atm ahead of the УР, 60 cars' 0.2 .. 0.45 and slower
// (train_test, "I by the train's length").
// 2026-11-26, twice that (testers: with the ЭП1 and 7 cars, the ЭД2Т's 8,
// the pipe rose in I as a freight train's of 50-60 cars).
// 2026-12-04, 130 / 130 with the pipe's turbulent friction (it holds the
// air at the engine): after 2 s of I 7 cars' pipe runs 1.8 atm ahead of the
// УР (2.1 before), 10 cars' 1.4 (1.5), 60 cars' 1.4 (1.1); at 160 the 60
// cars' rose to 6.6, a little short of the main reservoir.
constexpr float direct_gain = 0.13f;       // m³/(s·atm)
constexpr float direct_feed = 0.13f;       // m³·atm/s
constexpr float emergency_valve = 0.050f;  // VI: m³/(s·atm) to the atmosphere

// I held a second or two (testers' note 2026-12-06 on the 394): the pipe at
// the engine rises over where it stood by at most this, MPa, by the train's
// length (the wave's return from the tail, 2L / 343 m/s) and the time held,
// the table's rows linear between, for a pipe at 0.53 MPa and a main
// reservoir at 0.80; the flow grows with the main reservoir's lead over the
// pipe, so the rise is taken in proportion to it. Past 2 s the 2 s figure
// holds until the wave is back from the tail, then the cap rises at
// direct_cap_growth: a long hold (the release of a long train) as before.
float direct_rise_mpa(const float length, const float held) {
    constexpr float lengths[] = {50.0f, 100.0f, 150.0f, 200.0f, 250.0f, 300.0f, 350.0f};
    constexpr float one_s[] = {0.270f, 0.142f, 0.095f, 0.083f, 0.083f, 0.083f, 0.083f};
    constexpr float two_s[] = {0.270f, 0.270f, 0.190f, 0.142f, 0.114f, 0.095f, 0.083f};
    const auto row = [&](const float* column) {
        if (length <= lengths[0]) return column[0];
        for (int k = 1; k < 7; ++k) {
            if (length <= lengths[k]) {
                const float f = (length - lengths[k - 1]) / (lengths[k] - lengths[k - 1]);
                return column[k - 1] + f * (column[k] - column[k - 1]);
            }
        }
        return column[6];
    };
    const float f = std::clamp(held - 1.0f, 0.0f, 1.0f);
    return row(one_s) + f * (row(two_s) - row(one_s));
}
constexpr float mpa_to_atm = 1.0f / 0.0980665f;
constexpr float direct_table_lead = (0.80f - 0.53f) * mpa_to_atm; // the table's main reservoir over the pipe, atm
constexpr float direct_cap_growth = 2.0f;                          // atm/s

float car_length(const CarState& car) {
    return car.definition && car.definition->length > 1.0f ? car.definition->length : 14.0f;
}

float reservoir_volume(const formats::EngineDefinition& engine) { return main_reservoir_volume(engine); }

// The load mode of a car's 483: as a hand set it, else by its mass.
DistributorLoad load_of(const CarState& car) {
    return effective_load(car.distributor.load, car.definition ? car.definition->mass : 60000.0f);
}


// A script's trouble goes to the console once, not once a car or a step.
void report_once(const std::string& message) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    const std::lock_guard lock(mutex);
    if (reported.insert(message).second) std::cerr << message << '\n';
}

} // namespace

float orifice_flow(const float pressure, const float bore_mm) {
    // Choked or not, the flow goes with the orifice's area.
    const float scale = bore_mm / 33.0f;
    return end_cock_flow(pressure) * scale * scale;
}

float main_reservoir_volume(const formats::EngineDefinition& engine) {
    // RTS content gives AirBrakesMainResVolume in litres (175 .. 2020 in the
    // MaDaDev install) or, MSTS style, cubic feet (1 .. 84: the ВЛ80Т's 66,
    // the ЧС2т's 84). At a border of 50 the ВЛ80Т's 66 ft³ (1.9 m³) read as
    // 66 litres, and its compressors cycled every few seconds (2026-11-13).
    const float v = engine.main_reservoir_volume;
    if (v <= 0.0f) return 1.0f;
    return v > 100.0f ? v * 0.001f : v * 0.0283f;
}

void RealisticAir::save(StateWriter& out) const {
    for (std::size_t i = 0; i < air_.size(); ++i) {
        const auto& a = air_[i];
        out.put("a" + std::to_string(i) + ".state", a.braking, a.emergency, a.reference, a.last_pipe, a.wave, a.accelerator, a.ep_chamber,
                a.ep_side, a.pipe_low);
        if (a.auto_control >= 0.0f) out.put("a" + std::to_string(i) + ".auto", a.auto_control, a.auto_load);
    }
    out.put_list("air.links", link_flow_);
}

void RealisticAir::restore(const StateReader& in) {
    for (std::size_t i = 0; i < air_.size(); ++i) {
        auto& a = air_[i];
        in.get("a" + std::to_string(i) + ".state", a.braking, a.emergency, a.reference, a.last_pipe, a.wave, a.accelerator, a.ep_chamber,
               a.ep_side, a.pipe_low);
        if (!in.get("a" + std::to_string(i) + ".auto", a.auto_control, a.auto_load)) a.auto_control = a.auto_load = -1.0f;
    }
    std::vector<float> links;
    if (in.get_list("air.links", links) && links.size() == link_flow_.size()) {
        link_flow_ = std::move(links);
    } else {
        std::fill(link_flow_.begin(), link_flow_.end(), 0.0f);
    }
}

void RealisticAir::cut(const std::vector<CarState>& cars, const std::size_t index, RealisticAir& rear) {
    if (air_.size() != cars.size()) reset(cars);
    rear.air_.clear();
    rear.link_flow_.clear();
    rear.starts_.clear();
    rear.fired_.clear();
    rear.fronts_ = fronts_;
    if (index == 0 || index >= air_.size()) return;
    rear.air_.assign(std::make_move_iterator(air_.begin() + static_cast<std::ptrdiff_t>(index)), std::make_move_iterator(air_.end()));
    air_.erase(air_.begin() + static_cast<std::ptrdiff_t>(index), air_.end());
    // Link k joins car k and k + 1: the one at the cut goes.
    if (link_flow_.size() + 1 == air_.size() + rear.air_.size()) {
        rear.link_flow_.assign(link_flow_.begin() + static_cast<std::ptrdiff_t>(index), link_flow_.end());
        link_flow_.resize(index - 1);
    } else {
        link_flow_.assign(air_.size() - 1, 0.0f);
        rear.link_flow_.assign(rear.air_.size() - 1, 0.0f);
    }
}

void RealisticAir::join(const std::vector<CarState>& cars, RealisticAir& other, const std::vector<CarState>& other_cars, const bool other_ahead) {
    if (air_.size() != cars.size()) reset(cars);
    if (other.air_.size() != other_cars.size()) other.reset(other_cars);
    if (link_flow_.size() + 1 != air_.size()) link_flow_.assign(air_.empty() ? 0 : air_.size() - 1, 0.0f);
    if (other.link_flow_.size() + 1 != other.air_.size()) other.link_flow_.assign(other.air_.empty() ? 0 : other.air_.size() - 1, 0.0f);
    // Their emergency fronts' ids after ours: a front passes a car once.
    for (auto& a : other.air_) {
        if (a.front != 0) a.front += fronts_;
        if (a.front_coming != 0) a.front_coming += fronts_;
    }
    fronts_ += other.fronts_;
    if (other_ahead) {
        other.air_.insert(other.air_.end(), std::make_move_iterator(air_.begin()), std::make_move_iterator(air_.end()));
        air_ = std::move(other.air_);
        if (!air_.empty() && !other_cars.empty() && !cars.empty()) other.link_flow_.push_back(0.0f);
        other.link_flow_.insert(other.link_flow_.end(), link_flow_.begin(), link_flow_.end());
        link_flow_ = std::move(other.link_flow_);
    } else {
        if (!cars.empty() && !other_cars.empty()) link_flow_.push_back(0.0f);
        link_flow_.insert(link_flow_.end(), other.link_flow_.begin(), other.link_flow_.end());
        air_.insert(air_.end(), std::make_move_iterator(other.air_.begin()), std::make_move_iterator(other.air_.end()));
    }
    other.air_.clear();
    other.link_flow_.clear();
}

void RealisticAir::reverse(const std::vector<CarState>& cars) {
    if (air_.size() != cars.size()) return; // a step starts it afresh from the cars
    std::reverse(air_.begin(), air_.end());
    std::reverse(link_flow_.begin(), link_flow_.end());
    for (auto& flow : link_flow_) flow = -flow;
}

void RealisticAir::reset(const std::vector<CarState>& cars) {
    air_.assign(cars.size(), {});
    link_flow_.assign(cars.empty() ? 0 : cars.size() - 1, 0.0f);
    for (std::size_t i = 0; i < cars.size(); ++i) {
        if (cars[i].definition) air_[i].type = distributor_kind(*cars[i].definition);
        air_[i].reference = cars[i].pipe;
        air_[i].last_pipe = cars[i].pipe;
        // The car's own distributor in Luau (ORTSBrakeDistributor), each car
        // its own VM; a script that does not load is reported once and the
        // built-in one works.
        const auto* definition = cars[i].definition;
        if (!definition) continue;
        const auto& brakes = definition->brakes;
        if (brakes.distributor_script.empty()) continue;
        if (brakes.distributor_source.empty()) {
            report_once("brakes: " + definition->name + ": " + brakes.distributor_error);
            continue;
        }
        std::string error;
        air_[i].script = ScriptDistributor::load(brakes.distributor_source, brakes.distributor_script, error);
        if (!air_[i].script) report_once("brakes: " + definition->name + ": " + error);
    }
}

void RealisticAir::step(std::vector<CarState>& cars, const AirInputs& inputs, const float dt) {
    const std::size_t n = cars.size();
    if (air_.size() != n) reset(cars);
    if (n == 0) return;
    std::vector<float> volume(n);
    for (std::size_t i = 0; i < n; ++i) volume[i] = car_length(cars[i]) * pipe_area;
    const auto& demands = *inputs.demands;

    // The distributor each car carries now (the car menu may change it).
    for (std::size_t i = 0; i < n; ++i) {
        if (cars[i].definition) air_[i].type = distributor_kind(*cars[i].definition);
    }
    // Sub-steps of under 2 ms (the distributors' quick service and
    // thresholds; the line itself needs less than L / c).
    const int steps = (std::max)(1, static_cast<int>(std::ceil(dt / max_substep)));
    const float h = dt / static_cast<float>(steps);
    if (link_flow_.size() + 1 != n) link_flow_.assign(n > 0 ? n - 1 : 0, 0.0f);
    std::vector<float> flow(n);
    std::vector<float> fed(n, 0.0f); // atm the valves fed into each car's pipe this step
    for (int s = 0; s < steps; ++s) {
        std::fill(flow.begin(), flow.end(), 0.0f);
        // The pipe between joined neighbours: the flow follows the pressure
        // difference against its inertia and friction (semi-implicit).
        for (std::size_t i = 0; i + 1 < n; ++i) {
            auto& q = link_flow_[i];
            if (!inputs.joined[i]) {
                q = 0.0f;
                continue;
            }
            const float length = 0.5f * (car_length(cars[i]) + car_length(cars[i + 1]));
            const float inertia = length / (sound_speed * sound_speed * pipe_area);
            const float absolute = 0.5f * (cars[i].pipe + cars[i + 1].pipe) + 1.0f;
            const float resistance = pipe_resistance * length + pipe_turbulence * length * std::abs(q) / absolute;
            q = (q + h * (cars[i].pipe - cars[i + 1].pipe) / inertia) / (1.0f + h * resistance / inertia);
            flow[i] -= q * h;
            flow[i + 1] += q * h;
        }
        for (std::size_t i = 0; i < n; ++i) {
            auto& car = cars[i];
            // Open ends vent; every car leaks a little.
            const bool front_open = (car.pipe_ends & pipe_hose_front) && !(car.pipe_ends & pipe_cock_front);
            const bool rear_open = (car.pipe_ends & pipe_hose_rear) && !(car.pipe_ends & pipe_cock_rear);
            // Each open end through its cock's bore (two when parted with both open).
            const int open_ends = (front_open ? 1 : 0) + (rear_open ? 1 : 0);
            if (open_ends > 0) flow[i] -= (std::min)(static_cast<float>(open_ends) * end_cock_flow(car.pipe) * h, car.pipe * volume[i]);
            if (car.definition) flow[i] -= car.definition->brakes.train_pipe_leak_rate * volume[i] * h;
            // Its wear's own leak, as the pipe's pressure drives it.
            if (car.wear.pipe_leak > 0.0f) flow[i] -= car.wear.pipe_leak / 60.0f * (car.pipe / 5.0f) * volume[i] * h;
            // The accelerator of a car gone into emergency vents its pipe for
            // a while (not a 292 with its plug at УВ: the accelerator is off).
            const bool accelerator_off = air_[i].type != DistributorKind::vr483 &&
                                         car.distributor.plug == DistributorPlug::no_accelerator;
            if (air_[i].accelerator > 0.0f) {
                if (air_[i].type == DistributorKind::vr483) {
                    // A 483: its own short discharge, not an accelerator's.
                    const float drop = (std::min)(air_[i].discharge, discharge_483_rate * h);
                    flow[i] -= drop * volume[i];
                    air_[i].discharge -= drop;
                } else if (!accelerator_off) {
                    flow[i] -= open_end_rate * volume[i] * car.pipe * h;
                }
                air_[i].accelerator -= h;
            }
            // The driver's valve of a locomotive working the pipe (395 relay).
            if (car.definition && car.definition->engine && i < inputs.has_controller->size() &&
                (*inputs.has_controller)[i] && demands[i].equalising >= 0.0f) {
                const auto& d = demands[i];
                const float vmr = reservoir_volume(*car.definition->engine);
                auto& held = air_[i];
                if (d.pipe_direct && !d.emergency) {
                    if (held.direct_held < 0.0f) {
                        held.direct_held = 0.0f;
                        held.direct_base = car.pipe;
                    }
                    held.direct_held += h;
                } else {
                    held.direct_held = -1.0f;
                }
                if (d.emergency) {
                    flow[i] -= emergency_valve * car.pipe * h;
                } else {
                    float q = relay_gain * (d.equalising - car.pipe);
                    q = std::clamp(q, -relay_vent, relay_feed);
                    // Feeding needs the main reservoir above the pipe, and
                    // the valve not in III (lap without feed: its leaks are
                    // not made up; until 2026-11-18 it held the pipe as IV).
                    if (q > 0.0f) q = d.pipe_feed ? (std::min)(q, relay_gain * (std::max)(car.main_reservoir - car.pipe, 0.0f)) : 0.0f;
                    // The relay holds the pipe at the УР: no overshoot in a sub-step.
                    const float most = (d.equalising - car.pipe) * volume[i];
                    q = q > 0.0f ? (std::min)(q * h, (std::max)(most, 0.0f)) : (std::max)(q * h, (std::min)(most, 0.0f));
                    if (d.pipe_direct && car.main_reservoir > car.pipe) {
                        // I: the wide channel holds the pipe up (the relay
                        // lets nothing out) and fills it from the main
                        // reservoir, at most till the two stand equal.
                        q = (std::max)(q, 0.0f);
                        const float gap = car.main_reservoir - car.pipe;
                        const float equal = gap * volume[i] * vmr / (volume[i] + vmr);
                        q += (std::min)((std::min)(direct_gain * gap, direct_feed) * h, (std::max)(equal - q, 0.0f));
                    }
                    // I held: the pipe at the engine at most the note's
                    // rise over where it stood (direct_rise_mpa), by the
                    // length of pipe joined to it.
                    if (held.direct_held >= 0.0f && q > 0.0f) {
                        float length = car_length(car);
                        for (std::size_t j = i; j > 0 && inputs.joined[j - 1]; --j) length += car_length(cars[j - 1]);
                        for (std::size_t j = i; j + 1 < n && inputs.joined[j]; ++j) length += car_length(cars[j + 1]);
                        // The table's share of its main reservoir's lead (0.27
                        // MPa at 50 m: up to the main reservoir), of this one's.
                        const float lead = (std::max)((car.main_reservoir - held.direct_base) / direct_table_lead, 0.0f);
                        float cap = held.direct_base + direct_rise_mpa(length, held.direct_held) * mpa_to_atm * lead;
                        const float back = (std::max)(2.0f, 2.0f * length / 343.0f);
                        if (held.direct_held > back) cap += direct_cap_growth * (held.direct_held - back);
                        q = (std::min)(q, (std::max)(cap - car.pipe, 0.0f) * volume[i]);
                    }
                    flow[i] += q;
                    if (q > 0.0f) {
                        car.main_reservoir = (std::max)(car.main_reservoir - q / vmr, 0.0f);
                        fed[i] += q / volume[i];
                    }
                }
            }
        }
        for (std::size_t i = 0; i < n; ++i) cars[i].pipe = (std::max)(cars[i].pipe + flow[i] / volume[i], 0.0f);

        // Distributors.
        for (std::size_t i = 0; i < n; ++i) {
            auto& car = cars[i];
            auto& a = air_[i];
            const float p = car.pipe;
            const float rate = (p - a.last_pipe) / h;
            a.last_pipe = p;
            if (!car.definition || !(car.definition->brakes.system & 5)) continue;
            const bool was_emergency = a.emergency;
            std::uint32_t front = 0; // the front the wave brought this sub-step
            // The emergency accelerator: a fast fall, or the wave arriving.
            if (a.wave >= 0.0f) {
                a.wave -= h;
                if (a.wave <= 0.0f) {
                    a.wave = -1.0f;
                    if (!a.emergency) front = a.front_coming;
                    a.emergency = true;
                }
            }
            // The front starts where the pipe is opened: an open end (a
            // parted train, an uncoupled hose) or the driver's valve in VI;
            // it reaches the other cars at the wave speed (the flow model
            // alone would carry it faster than sound). At an open end only
            // an emergency accelerator starts it, a 292's (a 305's) not
            // plugged off: a 483 has none and brakes by its own pipe
            // (testers' note 2026-12-04, Т07: the tail's end cock opened for
            // 8-10 s is no emergency of the whole train; the wagons that
            // brake come of the pipe at each. Until then a 483 at an open
            // end started the front too, and every wagon went into
            // emergency).
            const bool end_open = ((car.pipe_ends & pipe_hose_front) && !(car.pipe_ends & pipe_cock_front)) ||
                                  ((car.pipe_ends & pipe_hose_rear) && !(car.pipe_ends & pipe_cock_rear));
            const bool accelerator = a.type != DistributorKind::vr483 && car.distributor.plug != DistributorPlug::no_accelerator;
            // The chamber's lag behind the pipe, then the chamber follows.
            const float lag = accelerator ? a.chamber - p : 0.0f;
            a.chamber += (p - a.chamber) * (std::min)(h / accelerator_chamber_time, 1.0f);
            using Cause = Train::EmergencyStart::Cause;
            Cause cause = Cause::restored;
            // A 292's (a 305's) accelerator: its pipe fell faster than its
            // chamber follows (an open end, a neighbour's accelerator
            // venting, VI's fall). Until 2026-12-06 only at an open end,
            // and it sent the front down the whole train (testers' note:
            // each accelerator by the fall at its own car).
            // Not at a car whose own driver's valve works the pipe: its
            // exhaust after I lets an overcharge out there fast, no
            // emergency (a lone engine's pipe fell 3 atm in a second).
            const bool own_valve = i < inputs.has_controller->size() && (*inputs.has_controller)[i] && demands[i].equalising >= 0.0f &&
                                   !demands[i].emergency;
            if (!a.emergency && accelerator && !own_valve && p < accelerator_below && lag > accelerator_open_gap) {
                a.emergency = true;
                a.local = true;
                cause = end_open ? Cause::open_end : Cause::fast_fall;
                if (starts_.size() < 64) starts_.push_back({.car = i, .cause = cause});
                if (fired_.size() < 256) fired_.push_back(i);
            }
            // The driver's valve in VI starts the front at its own locomotive
            // as it opens (the ЭПК, a stop valve too). Held open, it starts
            // no new one each time the car has left emergency: a cab with its
            // valve off the pipe vents nothing here, and its ЭПК tripped and
            // held (a КЛУБ left on in the other section's cab) sent a front
            // down the train again and again (testers 2026-12-05: on the move
            // the train went into emergency by itself, then the pipe never
            // charged past 2-3 atm at the tail in II).
            const bool asked = i < inputs.has_controller->size() && (*inputs.has_controller)[i] && demands[i].emergency;
            if (!a.emergency && asked && !a.asked) {
                a.emergency = true;
                cause = Cause::valve;
            }
            a.asked = asked;
            // Its front: the wave's, else a new one starting here (an open
            // end, VI; restored in emergency).
            if (a.emergency && !a.local && (!was_emergency || a.front == 0)) {
                if (front != 0) {
                    a.front = front;
                } else {
                    a.front = ++fronts_;
                    if (starts_.size() < 64) starts_.push_back({.car = i, .cause = cause});
                }
            }
            if (a.emergency && a.front != 0 && a.accelerator > 0.0f) {
                // The front moves on to the neighbours at the wave speed,
                // carried by the accelerators while they vent (a car still
                // in emergency once its accelerator has closed sends no new
                // front: a neighbour that charged again stays released).
                const auto delay = [&](const std::size_t j) {
                    return 0.5f * (car_length(car) + car_length(cars[j])) / emergency_wave_speed(air_[j].type);
                };
                const auto send = [&](const std::size_t j) {
                    auto& next = air_[j];
                    if (next.emergency || next.wave >= 0.0f || next.front == a.front) return;
                    next.wave = delay(j);
                    next.front_coming = a.front;
                };
                if (i > 0 && inputs.joined[i - 1]) send(i - 1);
                if (i + 1 < n && inputs.joined[i]) send(i + 1);
            }
            // The distributor: the car's script, else the built-in one.
            const auto kind = a.type;
            // The release valve pulled (the car menu) on a braked car: a 483
            // vents its РК and releases at once, its ЗР kept; a 292 vents its
            // ЗР until the pipe stands above it (ts.h Wagon Flags1; RTS bleeds
            // the cylinder only, which the distributor here would fill again).
            if ((car.valves & valve_release) && a.braking && !a.emergency) {
                if (kind == DistributorKind::vr483) a.reference = (std::min)(a.reference, p);
                else car.auxiliary = (std::max)(car.auxiliary - 0.5f * h, 0.0f);
            }
            // The 265А-1 auto mode: the 483 on its medium mode fills the
            // relay's control line; the relay fills the ТЦ by the load its
            // damper has set (auto_mode.hpp).
            const bool auto_mode = inputs.auto_mode && auto_mode_fitted(*car.definition);
            float auto_full = 0.0f; // the full service ТЦ for that load
            if (auto_mode) {
                const auto masses = auto_mode_masses(*car.definition);
                a.auto_load = step_auto_mode_damper(a.auto_load, auto_mode_load(car.definition->mass, masses), h);
                auto_full = auto_mode_full_cylinder(a.auto_load, masses.tare);
                // Put under it with its cylinder braked: the line as it would stand.
                if (a.auto_control < 0.0f) a.auto_control = (std::min)(car.cylinder * auto_mode_control_full / auto_full, auto_mode_control_full);
            } else {
                a.auto_control = -1.0f;
                a.auto_load = -1.0f;
            }
            const auto load = auto_mode ? DistributorLoad::medium : load_of(car);
            const DistributorCar device{
                .kind = kind,
                .full_cylinder = auto_mode ? auto_mode_control_full : distributor_full_cylinder(kind, load),
                .ratio = car.definition->brakes.triple_valve_ratio,
                .pipe_volume = volume[i],
                .auxiliary_volume = distributor_auxiliary_volume(kind),
                .cylinder_volume = auto_mode ? auto_mode_control_volume : distributor_cylinder_volume,
                .mass = car.definition->mass,
                .ep = (car.definition->brakes.system & 2) != 0,
                .ep_fill = car.ep_fill,
                .load = load,
                .mountain = car.distributor.mountain,
                .plug = car.distributor.plug,
                .pace = car.wear.pace,
                .sensitivity = car.wear.sensitivity,
            };
            DistributorState state{car.pipe, car.auxiliary, auto_mode ? a.auto_control : car.cylinder, a.reference, a.braking, a.emergency,
                                   a.ep_chamber, a.ep_side, a.pipe_low, a.channel};
            bool stepped = false;
            // A built-in one named (the car menu, a mod) stands in for a script.
            if (a.script && car.definition->brakes.distributor == formats::BrakeDistributor::inferred) {
                std::string error;
                stepped = a.script->step(state, device, rate, car.ep, h, error, car.ep_command);
                if (!stepped) {
                    report_once("brakes: " + car.definition->name + ": " + error + " (the built-in distributor takes over)");
                    a.script.reset();
                }
            }
            if (!stepped) step_distributor(state, device, rate, car.ep, h, car.ep_command);
            car.pipe = state.pipe;
            car.auxiliary = state.auxiliary;
            if (auto_mode) {
                // The relay: the ТЦ to the control line's share of the full
                // service by the load, from the ЗР; in lap it fills a leak
                // again while the 483 holds the line; out as the line falls.
                a.auto_control = state.cylinder;
                step_auto_mode_relay(car.cylinder, car.auxiliary, auto_mode_target(a.auto_control, auto_full), distributor_auxiliary_volume(kind),
                                     distributor_cylinder_volume, h);
            } else {
                car.cylinder = state.cylinder;
            }
            a.reference = state.reference;
            a.braking = state.braking;
            a.ep_chamber = state.ep_chamber;
            a.ep_side = state.ep_side;
            a.pipe_low = state.pipe_low;
            a.channel = state.channel;
            if (state.discharge) car.distributor_discharge = true;
            // A script may start the emergency front itself.
            if (state.emergency && !a.emergency) {
                a.emergency = true;
                a.front = ++fronts_;
                if (starts_.size() < 64) starts_.push_back({.car = i, .cause = Train::EmergencyStart::Cause::script});
            }
            // Gone into emergency: its accelerator opens for 3 s.
            if (a.emergency && !was_emergency) {
                a.accelerator = a.local ? accelerator_most_time : accelerator_time;
                a.discharge = discharge_483;
            }
            // Recovery: once the pipe is charged again the car leaves
            // emergency, not before its accelerator has closed (3 s; a 483
            // too, its discharge a tenth of a second's: until 2026-12-05 its
            // pipe filled again from the neighbours at once, and only the
            // front sent again and again took a train down in VI).
            // A local accelerator closes once its chamber has nearly caught
            // up with the pipe.
            if (a.local && a.accelerator > 0.0f && a.accelerator < accelerator_most_time - accelerator_least_time &&
                a.chamber - p < accelerator_close_gap)
                a.accelerator = 0.0f;
            if (a.emergency && a.accelerator <= 0.0f && p > 3.5f && rate > 0.0f) {
                a.emergency = false;
                a.local = false;
            }
            // Its cylinder leaks (wear). A 483 keeps it filled from its ЗР,
            // the ЗР from the pipe, so a braked train's pipe leaks more; a
            // 292 does not (its piston stays in lap: the cylinder falls), a
            // 305 on its side does (its relay, from the ЗР).
            if (car.wear.cylinder_leak > 0.0f && car.cylinder > 0.0f) {
                const float lost = (std::min)(car.cylinder, car.wear.cylinder_leak / 60.0f * (car.cylinder / 3.8f) * h);
                car.cylinder -= lost;
                if (kind != DistributorKind::vr483 && a.braking && !a.ep_side) {
                    const float ratio = car.definition->brakes.triple_valve_ratio > 0.5f ? car.definition->brakes.triple_valve_ratio : 3.0f;
                    a.reference -= lost / ratio;
                }
            }
        }
    }
    // The valves' feed over the step (the cab's air sounds).
    for (std::size_t i = 0; i < n; ++i) cars[i].valve_feed = dt > 0.0f ? fed[i] / dt : 0.0f;
    for (std::size_t i = 0; i < n; ++i) cars[i].distributor_channel = air_[i].channel;
    for (std::size_t i = 0; i < n; ++i) cars[i].control = air_[i].type == DistributorKind::vr483 ? air_[i].reference : cars[i].auxiliary;
}

} // namespace openrts::simulation::detail
