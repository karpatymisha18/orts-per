// openRTS's КЛУБ-У (simulation/klub.hpp, the replacement of Brakes.dll's,
// docs/brakes-dll-replacement.md step 3): each rule as
// the installed КЛУБ follows it. The whole of it is set against
// Brakes.dll's golden runs by `openrts-train-check --klub shadow`
// (openrts.content.klub_*).
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include <openrts/simulation/klub.hpp>
#include <openrts/simulation/klub_screen.hpp>

namespace {

using namespace openrts::simulation;
namespace f = klub_flag;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }
}

bool near(const double a, const double b, const double within = 0.01) { return std::abs(a - b) <= within; }

constexpr float dt = 0.05f;
constexpr float kmh = 1.0f / 3.6f;

struct Rig {
    KlubSettings settings{.setup = 7, .alsn_delay = 5.0f, .green_speed = 120.0f, .yellow_speed = 60.0f, .block_length = 1000.0f,
                          .ept = true};
    KlubState state;
    KlubOutput out;
    std::vector<KlubSignal> signals{KlubSignal{.distance = 2000.0f, .aspect = {7, 0, 0, 0}, .flags = 1}};
    float speed = 0.0f; // m/s
    float limit = 120.0f * kmh;
    float next_limit = -1.0f, next_distance = -1.0f;
    bool epk_key = true, powered = true;
    bool rb_held = false, rbs_held = false;
    // The ЭПК key turned this step (to `epk_key_to`); cleared after it.
    bool epk_key_turned = false, epk_key_to = false;
    float alsn_frequency = 0.0f; // the route's ALSN frequency, Hz (0 unknown)
    // Cars ahead of the engine (coupled behind a train): its Cabin::Signal 8,
    // as the host gives a cab that is not the leading one.
    bool cars_ahead = false;
    KlubInputs::ElectronicMap ek; // openRTS's map's answer (not given: Brakes.dll's way)
    std::vector<std::uint16_t> sounds;
    // One step; the signals and the next post come closer as it runs.
    void step(const std::vector<KlubPress>& keys = {}, const bool rb = false) {
        KlubInputs in;
        in.dt = dt;
        in.speed = speed;
        in.signals = signals;
        in.cab_signal = signals.empty() ? KlubSignal{} : signals.front();
        if (cars_ahead) in.cab_signal = KlubSignal{.aspect = {8, 0, 0, 0}};
        in.cars_ahead = cars_ahead;
        in.limit = limit;
        in.next_limit = next_limit;
        in.next_limit_distance = next_distance;
        in.powered = powered;
        in.epk_key = epk_key;
        in.keys = keys;
        in.rb = rb;
        in.rb_held = rb_held;
        in.rbs_held = rbs_held;
        in.alsn_frequency = alsn_frequency;
        in.ek = ek;
        in.epk_key_turned = epk_key_turned;
        in.epk_key_to = epk_key_to;
        epk_key_turned = false;
        step_klub(state, settings, in, out);
        sounds.insert(sounds.end(), out.sounds.begin(), out.sounds.end());
        for (auto& g : signals) g.distance -= speed * dt;
        if (!signals.empty() && signals.front().distance <= 0.0f) signals.erase(signals.begin());
        if (next_distance >= 0.0f) {
            next_distance -= speed * dt;
            if (next_distance <= 0.0f) {
                limit = next_limit;
                next_limit = next_distance = -1.0f;
            }
        }
    }
    void run(const float seconds) {
        for (float t = 0.0f; t < seconds - 1e-4f; t += dt) step();
    }
    void press(const KlubKey key, const std::uint8_t digit = 0) { step({KlubPress{key, digit}}); }
    void track(const std::uint8_t number) {
        press(KlubKey::track);
        press(KlubKey::digit, number);
        press(KlubKey::enter);
        press(KlubKey::digit, 1);
        press(KlubKey::enter);
    }
    bool heard(const std::uint16_t code) const {
        for (const auto c : sounds)
            if (c == code) return true;
        return false;
    }
    int times(const std::uint16_t code) const {
        int n = 0;
        for (const auto c : sounds) n += c == code ? 1 : 0;
        return n;
    }
};

void test_aspect_delay() {
    Rig rig;
    rig.run(1.0f);
    check(rig.state.signal.aspect[0] == 7, "green at the start");
    rig.signals.front().aspect[0] = 3;
    rig.run(4.5f);
    check(rig.state.signal.aspect[0] == 7, "a new aspect is held for ALSN_DELAY");
    rig.run(1.0f);
    check(rig.state.signal.aspect[0] == 3, "and taken after it");
}

// A DISTANCE head at RESTRICTING before the train signal (a white marker,
// "T_Always_W" of the routes' sigcfg): Б, whatever the signal beyond gives
// (testers 2026-12-18: the next signal's aspect shown, as if no marker).
void test_distance_marker_white() {
    Rig rig;
    rig.signals = {KlubSignal{.distance = 300.0f, .aspect = {0, 2, 0, 0}, .flags = 2},
                   KlubSignal{.distance = 1500.0f, .aspect = {7, 0, 0, 0}, .flags = 1}};
    rig.speed = 5.0f;
    rig.run(8.0f);
    check(rig.state.signal.aspect[0] == 2, "a white marker ahead: Б, got " + std::to_string(rig.state.signal.aspect[0]));
}

void test_curve_with_the_ek() {
    Rig rig;
    rig.track(1);
    check((rig.state.track & 0x7F) == 1 && (rig.state.track & 0x80), "П 1 ВВОД 1 ВВОД: track 1, the right one");
    rig.signals = {KlubSignal{.distance = 500.0f, .aspect = {1, 0, 0, 0}, .flags = 1}};
    rig.run(6.0f);
    check(rig.state.signal.aspect[0] == 1, "КЖ");
    check(near(rig.state.permitted, 40.0), "КЖ with the ЭК: 0.08 km/h a metre to the signal (500 m: 40)");
    rig.signals.front().distance = 100.0f;
    rig.run(0.1f);
    check(near(rig.state.permitted, 10.0), "at least 10");
    // A speed post at 60 ahead under a green: the curve to it.
    Rig post;
    post.track(1);
    post.next_limit = 60.0f * kmh;
    post.next_distance = 500.0f;
    post.run(0.1f);
    check(near(post.state.permitted, 60.0 + 0.08 * 500.0, 0.1), "the curve to a post: its speed + 0.08 a metre");
}

// openRTS's map: matched, the target its distance (the entered track's
// signal) with the codes' aspect; nothing for the number, "без ЭК" as with
// no track entered, the number kept.
void test_electronic_map() {
    Rig rig;
    rig.track(3);
    rig.signals = {KlubSignal{.distance = 900.0f, .aspect = {1, 0, 0, 0}, .flags = 1}};
    rig.ek = {.given = true, .matched = true, .has_target = true, .distance = 500.0f};
    rig.run(6.0f);
    check(klub_ek(rig.state) && rig.state.signal.aspect[0] == 1, "the map's ЭК: КЖ as the codes give it");
    check(near(rig.state.signal_metres, 500.0) && near(rig.state.permitted, 40.0), "the curve to the map's target (500 m: 40), not the next signal's 900 m");
    Rig off;
    off.track(7);
    off.signals.front().aspect[0] = 3;
    off.ek = {.given = true, .matched = false};
    off.run(6.0f);
    check(!klub_ek(off.state) && (off.state.track & 0x7F) == 7, "the map has nothing for 7: без ЭК, 7 kept");
    check(near(off.state.target_speed, 60.0) && near(off.state.target_distance, 1000.0), "Ж without the ЭК: KLUB_YLSPD at KLUB_BLUCH");
    off.ek.matched = true;
    off.ek.has_target = true;
    off.ek.distance = 1500.0f;
    off.run(0.1f);
    check(klub_ek(off.state), "the map has it again: the ЭК");
}

// The track's sign put right by the train's direction (testers
// 2026-12-09): an even train's even track entered НП is ПР after 6 s, not
// at 5; an odd train's even track ПР becomes НП; its odd one ПР; the
// direction not known: as entered.
void test_sign_by_direction() {
    Rig even;
    even.ek = {.given = true, .matched = true, .has_target = true, .distance = 500.0f, .parity = 1};
    even.press(KlubKey::track);
    even.press(KlubKey::digit, 4);
    even.press(KlubKey::enter);
    even.press(KlubKey::digit, 0);
    even.press(KlubKey::enter);
    check(even.state.track == 4, "even, 4 entered НП");
    even.run(5.0f);
    check(even.state.track == 4, "even, 4 НП: still НП at 5 s");
    even.run(1.2f);
    check(even.state.track == (4 | 0x80u), "even, 4 НП: ПР after 6 s");
    even.run(10.0f);
    check(even.state.track == (4 | 0x80u), "even, 4: ПР stays");
    Rig odd;
    odd.ek = {.given = true, .matched = true, .has_target = true, .distance = 500.0f, .parity = -1};
    odd.track(4);
    odd.run(6.5f);
    check(odd.state.track == 4, "odd, 4 entered ПР: НП after 6 s");
    odd.track(3);
    odd.run(6.5f);
    check(odd.state.track == (3 | 0x80u), "odd, 3 ПР: kept");
    Rig unknown;
    unknown.ek = {.given = true, .matched = true, .has_target = true, .distance = 500.0f};
    unknown.track(4);
    unknown.run(10.0f);
    check(unknown.state.track == (4 | 0x80u), "the direction not known: ПР as entered");
}

// П N ВВОД waits for its признак правильности: the track (and the ЭК's
// number with it) changes at the second ВВОД (the testers' 2026-11-21);
// 0 at once.
void test_track_waits_for_its_sign() {
    Rig rig;
    rig.track(1);
    rig.press(KlubKey::track);
    rig.press(KlubKey::digit, 3);
    rig.press(KlubKey::enter);
    check((rig.state.track & 0xFF) == 0x81 && (rig.state.flags & klub_flag::right_entry),
          "П 3 ВВОД: ПРИЗН. ПРАВ. asked, track 1 (the right one) kept");
    check(rig.state.entry == 1, "the sign's field shows the last one (1, ПР)");
    rig.press(KlubKey::digit, 0);
    check(rig.state.entry == 0, "a digit replaces it");
    rig.press(KlubKey::enter);
    check(rig.state.track == 3 && !(rig.state.flags & klub_flag::right_entry), "its sign 0 ВВОД: track 3, not the right one");
    rig.press(KlubKey::track);
    check(rig.state.entry == 3, "П: the field shows the last track (3)");
    rig.press(KlubKey::digit, 5);
    check(rig.state.entry == 5, "a digit replaces it");
    rig.press(KlubKey::enter);
    check(rig.state.track == 3 && rig.state.entry == 0, "П 5 ВВОД: still 3, the field 0 (НП)");
    rig.press(KlubKey::digit, 1);
    rig.press(KlubKey::enter);
    check(rig.state.track == (5 | 0x80u), "1 ВВОД: track 5, the right one");
    rig.press(KlubKey::track);
    rig.press(KlubKey::digit, 2);
    rig.press(KlubKey::enter);
    rig.press(KlubKey::enter);
    check(rig.state.track == (2 | 0x80u), "П 2 ВВОД ВВОД: track 2 with the last sign (ПР)");
    rig.press(KlubKey::track);
    rig.press(KlubKey::digit, 0);
    rig.press(KlubKey::enter);
    check(rig.state.track == 0 && !(rig.state.flags & klub_flag::right_entry) && !klub_ek(rig.state), "П 0 ВВОД: no track at once");
}

// Roman numerals in names as Arabic digits (testers 2026-12-11: 2-II as 2-2).
void test_arabic_numerals() {
    using openrts::simulation::klub_arabic_numerals;
    check(klub_arabic_numerals(u"2-II", false) == u"2-2", "2-II: 2-2");
    check(klub_arabic_numerals(u"ЧII", false) == u"Ч2", "ЧII: Ч2");
    check(klub_arabic_numerals(u"НМIIIВ", false) == u"НМ3В", "НМIIIВ: НМ3В");
    check(klub_arabic_numerals(u"НIV", false) == u"Н4", "НIV: Н4");
    check(klub_arabic_numerals(u"IIIЧ", false) == u"3Ч", "IIIЧ: 3Ч");
    check(klub_arabic_numerals(u"ІІІН", false) == u"3Н", "Ukrainian ІІІН: 3Н");
    check(klub_arabic_numerals(u"1II", false) == u"1-2", "1II: 1-2");
    check(klub_arabic_numerals(u"ЧXII", false) == u"Ч12", "ЧXII: Ч12");
    check(klub_arabic_numerals(u"НIIII", false) == u"НIIII", "IIII is not a numeral");
    check(klub_arabic_numerals(u"Н12", false) == u"Н12", "no Roman: as it is");
    check(klub_arabic_numerals(u"ПАВЛОВСК-I", true) == u"ПАВЛОВСК-1", "station: ПАВЛОВСК-I");
    check(klub_arabic_numerals(u"ТАГАНРОГ-I-ПАСС", true) == u"ТАГАНРОГ-1-ПАСС", "station: ТАГАНРОГ-I-ПАСС");
    check(klub_arabic_numerals(u"IЛОВАЙСЬК", true) == u"IЛОВАЙСЬК", "station: IЛОВАЙСЬК kept (a Ukrainian І)");
    check(klub_arabic_numerals(u"IМ. Т.ШЕВЧЕНКО", true) == u"IМ. Т.ШЕВЧЕНКО", "station: IМ. kept");

    // On the screen: the target signal's name in line 22.
    Rig rig;
    rig.track(1);
    rig.ek = {.given = true, .matched = true, .has_target = true, .distance = 1500.0f};
    rig.run(25.0f);
    KlubScreenInputs in;
    in.signal_name = u"ЧII";
    in.objects_line = false;
    KlubScreen screen;
    auto state = rig.state;
    state.redraw = 0.0f;
    draw_klub(state, rig.settings, in, screen);
    check(screen.bil[22].text == u"Ч2", "line 22: Ч2, got a text of " + std::to_string(screen.bil[22].text.size()));

    // The track's number with its sign also "без ЭК" (testers 2026-12-13: a
    // number the map has nothing for was shown without ПР or НП).
    Rig off;
    off.track(7);
    off.ek = {.given = true, .matched = false};
    off.run(25.0f);
    auto off_state = off.state;
    off_state.redraw = 0.0f;
    KlubScreen off_screen;
    draw_klub(off_state, off.settings, in, off_screen);
    const auto& shown = off_screen.bil[17].text;
    check(shown.size() >= 3 && shown.front() == u'7' && (shown.ends_with(u"ПР") || shown.ends_with(u"НП")),
          "без ЭК: track 7 with its sign, got a text of " + std::to_string(shown.size()));
}

// The next object line (KlubScreenInputs::objects_line): a crossing 300 m
// ahead takes the target signal's place, as Brakes.dll's; with the line off
// (openRTS's, the testers' 2026-11-21) the target signal stays.
void test_objects_line() {
    Rig rig;
    rig.track(1); // odd: the objects shown
    rig.ek = {.given = true, .matched = true, .has_target = true, .distance = 1500.0f};
    rig.run(25.0f); // the screen up (its first 20 s)
    const std::vector<KlubTrackItem> items{KlubTrackItem{.type = 5, .distance = 300.0f, .pos = 1}};
    KlubScreenInputs in;
    in.items = items;
    in.signal_name = u"Н1";
    KlubScreen with, without;
    auto state = rig.state;
    state.redraw = 0.0f; // a redraw's step: the lines are drawn then
    draw_klub(state, rig.settings, in, with);
    in.objects_line = false;
    draw_klub(state, rig.settings, in, without);
    check(with.bil[21].text == u"ПЕРЕЕЗД", "the objects' line: the crossing in the target's place");
    check(without.bil[21].text != u"ПЕРЕЕЗД" && without.bil[22].text != with.bil[22].text, "off: the target signal stays");
}

void test_without_the_ek() {
    Rig rig;
    rig.signals.front().aspect[0] = 3;
    rig.run(6.0f);
    check(near(rig.state.target_speed, 60.0) && near(rig.state.target_distance, 1000.0), "Ж without the ЭК: KLUB_YLSPD at KLUB_BLUCH");
    check(near(rig.state.permitted, 120.0), "far from it");
    rig.speed = 20.0f;
    rig.run(25.0f);
    check(near(rig.state.target_distance, 500.0, 2.0), "the distance run since the aspect counts down");
    check(near(rig.state.permitted, 60.0 + 0.08 * rig.state.target_distance, 0.5), "and the curve to it");
}

void test_vigilance() {
    Rig rig;
    rig.track(1);
    rig.speed = 40.0f * kmh;
    rig.limit = 30.0f * kmh;
    rig.run(1.0f);
    check(rig.state.flags & f::over_permitted, "over the permitted speed");
    check(rig.state.flags & f::vigilance, "a request at the redraw");
    rig.step({}, true);
    check(rig.state.flags & f::vigilance, "the РБ does not answer over the permitted speed");
    rig.run(1.0f);
    check(rig.heard(56), "the whistle at 5 s (the request's timer starts at 4.9)");
    check(!rig.out.vent, "not vented yet");
    rig.run(7.0f);
    check(rig.out.vent && rig.state.timer >= 45.0f, "the ЭПК at 12 s");
    // Under the permitted speed the РБ answers.
    Rig ok;
    ok.speed = 30.0f * kmh;
    ok.run(1.0f);
    ok.state.flags |= f::vigilance;
    ok.state.timer = 6.0f;
    ok.step({}, true);
    check(!(ok.state.flags & f::vigilance) && ok.state.timer == 0.0f, "the РБ answers under the permitted speed");
    check(ok.heard(57), "the whistle off");
}

// openRTS's САУТ brakes (saut_service_braking()): over its permitted speed a
// service application of 0.5 atm, deeper after 5 s, let go 3 km/h under it.
void test_saut_service_braking() {
    KlubSettings settings{.setup = 7 | 1, .alsn_delay = 5.0f, .green_speed = 120.0f, .yellow_speed = 60.0f, .ept = true};
    KlubState state;
    KlubOutput out;
    std::vector<KlubSignal> signals{KlubSignal{.distance = 5000.0f, .aspect = {7, 0, 0, 0}, .flags = 1}};
    const std::vector<SautInputs::Cab> cabs{SautInputs::Cab{.working = true, .on = true}};
    float speed = 0.0f;
    float limit = 120.0f * kmh;
    const auto run = [&](const float seconds) {
        for (float t = 0.0f; t < seconds - 1e-4f; t += dt) {
            KlubInputs in;
            in.dt = dt;
            in.speed = speed;
            in.signals = signals;
            in.cab_signal = signals.front();
            in.limit = limit;
            in.saut_in.own = true;
            in.saut_in.powered = true;
            in.saut_in.cabs = cabs;
            in.saut_in.equalising = 5.0f;
            step_klub(state, settings, in, out);
        }
    };
    speed = 50.0f * kmh;
    run(3.0f);
    check(out.saut_service == 0.0f, "САУТ: no braking under its permitted speed");
    limit = 30.0f * kmh;
    run(3.0f);
    check(near(out.saut_service, 0.5f), "САУТ: 0.5 atm over its permitted speed (" + std::to_string(out.saut_service) + ")");
    run(6.0f);
    check(near(out.saut_service, 0.8f), "САУТ: 0.3 atm deeper 5 s on (" + std::to_string(out.saut_service) + ")");
    speed = 20.0f * kmh;
    run(3.0f);
    check(out.saut_service == 0.0f, "САУТ: let go well under it");
    saut_service_braking() = false;
    speed = 50.0f * kmh;
    run(3.0f);
    check(out.saut_service == 0.0f, "САУТ: none with the setting off (as Brakes.dll)");
    saut_service_braking() = true;
}

void test_own_limit_clears() {
    // 120 km/h's m/s as a float, times 3.6 in double, stored in a float: the
    // limit kept at a signal (under 5 m) is let go once the train is past.
    Rig rig;
    rig.track(1);
    rig.speed = 10.0f;
    rig.signals = {KlubSignal{.distance = 3.0f, .aspect = {7, 0, 0, 0}, .flags = 1},
                   KlubSignal{.distance = 1000.0f, .aspect = {7, 0, 0, 0}, .flags = 1}};
    rig.step();
    check(rig.state.own_limit > 0.0f, "the limit kept at the signal");
    rig.run(1.0f);
    check(rig.state.own_limit == 0.0f, "and let go past it");
}

void test_kzh_then_white_is_red() {
    Rig rig;
    rig.signals.front().aspect[0] = 1;
    rig.run(6.0f);
    rig.signals = {};
    rig.run(6.0f);
    check(rig.state.signal.aspect[0] == 0, "no codes after КЖ: К, not Б");
    check(rig.state.permitted == 0.0f, "К: 0 km/h");
    rig.press(KlubKey::vk);
    check(rig.state.signal.aspect[0] == 0 && !(rig.state.flags & f::permit_20), "the ВК on К gives nothing without the РБ");
    Rig kzh;
    kzh.signals = {KlubSignal{.distance = 150.0f, .aspect = {1, 0, 0, 0}, .flags = 1}};
    kzh.run(6.0f);
    kzh.press(KlubKey::vk);
    kzh.run(0.1f);
    check(kzh.state.flags & f::permit_20, "the ВК standing on КЖ: 20 km/h");
    check(near(kzh.state.permitted, 20.0), "permitted 20");
    check(kzh.state.flags & f::stood_at_kzh, "stood within 200 m of it");
    // Stood at the red on КЖ, the signal opened on shunting (no codes): КЖ
    // until the train is past it, К then (not К at once, as the old RTS).
    Rig shunt;
    shunt.signals = {KlubSignal{.distance = 20.0f, .aspect = {1, 0, 0, 0}, .flags = 1},
                     KlubSignal{.distance = 900.0f, .aspect = {0, 0, 0, 0}, .flags = 1}};
    shunt.run(6.0f);
    shunt.signals.front().aspect[0] = 0;
    shunt.run(6.0f);
    check(shunt.state.signal.aspect[0] == 1, "the red opened on shunting: still КЖ before it");
    shunt.speed = 5.0f;
    shunt.run(6.0f);
    shunt.speed = 0.0f;
    shunt.run(6.0f);
    check(shunt.signals.size() == 1 && shunt.state.signal.aspect[0] == 0, "past it, no codes: К");
    // Opened white on its train head instead (code Б: RESTRICTING, as the
    // dispatcher's shunting order sets it; testers 2026-12-12: a train
    // running on КЖ got К and 0 at once), standing and running: КЖ until
    // it is past the signal.
    Rig white;
    white.signals = {KlubSignal{.distance = 20.0f, .aspect = {1, 0, 0, 0}, .flags = 1},
                     KlubSignal{.distance = 900.0f, .aspect = {0, 0, 0, 0}, .flags = 1}};
    white.run(6.0f);
    white.signals.front().aspect[0] = 2;
    white.signals.front().speed_limit = 40.0f / 3.6f;
    white.run(6.0f);
    check(white.state.signal.aspect[0] == 1, "the red opened white (Б), standing: still КЖ before it");
    Rig running;
    running.speed = 5.0f;
    running.signals = {KlubSignal{.distance = 300.0f, .aspect = {1, 0, 0, 0}, .flags = 1},
                       KlubSignal{.distance = 1200.0f, .aspect = {0, 0, 0, 0}, .flags = 1}};
    running.run(6.0f);
    check(running.state.signal.aspect[0] == 1, "running towards a red on КЖ");
    running.signals.front().aspect[0] = 2;
    running.signals.front().speed_limit = 40.0f / 3.6f;
    running.run(6.0f);
    check(running.state.signal.aspect[0] == 1 && running.state.permitted > 0.0f,
          "the red opened white (Б) while running: still КЖ, not К and 0 (aspect " + std::to_string(running.state.signal.aspect[0]) + ", permitted " +
              std::to_string(running.state.permitted) + ")");
    // 240 m left at 5 m/s: past it at 48 s, the ALSN's 5 s delay after.
    running.run(56.0f);
    check(running.signals.size() == 1 && running.state.signal.aspect[0] == 0,
          "running past the white, no codes: К (aspect " + std::to_string(running.state.signal.aspect[0]) + ")");
    // The ВК standing on К with the РБ or the РБС held: Б (the real КЛУБ-У
    // takes the РБС too; testers 2026-12-03).
    for (const bool rbs : {false, true}) {
        Rig red;
        red.signals.front().aspect[0] = 1;
        red.run(6.0f);
        red.signals = {};
        red.run(6.0f);
        (rbs ? red.rbs_held : red.rb_held) = true;
        red.press(KlubKey::vk);
        red.run(0.6f);
        check(red.state.signal.aspect[0] == 2 && red.state.permitted > 0.0f && red.state.permitted <= 43.5f,
              std::string("the ВК on К with the ") + (rbs ? "РБС" : "РБ") + " held: Б (aspect " +
                  std::to_string(red.state.signal.aspect[0]) + ", permitted " + std::to_string(red.state.permitted) + ")");
    }
}

// The ALSN's frequency (openRTS's; testers 2026-12-03): the route's at the
// start and in the ЭК mode, the F key's without the ЭК (25, 50, 75 in turn);
// another than the route's for 6 s, no codes: Б after З or Ж, К after КЖ.
void test_frequency() {
    Rig rig;
    rig.alsn_frequency = 25.0f;
    rig.run(6.0f);
    check(rig.state.frequency == 25 && rig.state.signal.aspect[0] == 7, "the route's 25 Hz from the start: З");
    rig.sounds.clear();
    rig.press(KlubKey::frequency);
    check(rig.state.frequency == 50 && rig.heard(3197) && rig.heard(3199), "F without the ЭК: 50 Hz, the key's sounds");
    rig.run(5.5f);
    check(!klub_codes_lost(rig.state) && rig.state.signal.aspect[0] == 7, "another frequency: the codes still taken for 6 s");
    rig.run(1.0f);
    check(klub_codes_lost(rig.state), "past 6 s: the codes lost");
    rig.run(6.0f); // ALSN_DELAY 5 s
    check(rig.state.signal.aspect[0] == 2 && rig.state.permitted > 0.0f && rig.state.permitted <= 43.5f,
          "no codes after З: Б (aspect " + std::to_string(rig.state.signal.aspect[0]) + ", permitted " + std::to_string(rig.state.permitted) + ")");
    {
        KlubScreen screen;
        auto state = rig.state;
        state.redraw = 0.0f;        // a redraw's step
        state.powered_time = 30.0f; // its start screen gone
        draw_klub(state, rig.settings, {}, screen);
        check(screen.bil[16].text == u"50ГЦ", "the screen shows the frequency chosen");
    }
    rig.press(KlubKey::frequency);
    check(rig.state.frequency == 75, "F: 75 Hz");
    rig.press(KlubKey::frequency);
    check(rig.state.frequency == 25 && !klub_codes_lost(rig.state), "F: 25 Hz again, the route's: the codes back");
    rig.run(6.0f);
    check(rig.state.signal.aspect[0] == 7, "З again");
    // КЖ, the frequency changed: К.
    Rig kzh;
    kzh.alsn_frequency = 50.0f;
    kzh.signals.front().aspect[0] = 1;
    kzh.run(6.0f);
    check(kzh.state.signal.aspect[0] == 1, "КЖ");
    kzh.press(KlubKey::frequency);
    kzh.run(12.5f);
    check((kzh.state.signal.aspect[0] == 0 || kzh.state.signal.aspect[0] == 8) && kzh.state.permitted == 0.0f,
          "no codes after КЖ: К, 0 km/h");
    // The ЭК mode: the route's, F changes nothing.
    Rig ek;
    ek.alsn_frequency = 25.0f;
    ek.track(1);
    ek.press(KlubKey::frequency);
    check(klub_ek(ek.state) && ek.state.frequency == 25, "the ЭК: F keeps the route's frequency");
    ek.alsn_frequency = 50.0f;
    ek.run(0.1f);
    check(ek.state.frequency == 50, "the ЭК: the route's frequency as it changes");
    // Not known (Brakes.dll's golden runs): no check.
    Rig unknown;
    unknown.press(KlubKey::frequency);
    unknown.run(12.0f);
    check(!klub_codes_lost(unknown.state) && unknown.state.signal.aspect[0] == 7, "the route's frequency unknown: codes always");
}

void test_rising_limit_waits() {
    Rig rig;
    rig.track(1);
    rig.press(KlubKey::data);
    for (int i = 0; i < 3; ++i) rig.press(KlubKey::enter);
    rig.press(KlubKey::digit, 6);
    rig.press(KlubKey::enter);
    rig.press(KlubKey::enter);
    check(rig.state.wagons == 6, "6 wagons entered");
    rig.limit = 60.0f * kmh;
    rig.run(1.0f);
    rig.limit = 120.0f * kmh;
    rig.speed = 10.0f;
    rig.run(7.0f);
    check(near(rig.state.limit, 60.0), "the old limit holds while the train runs its length (6 x 14 m, ЭПТ or not)");
    rig.run(3.0f);
    check(near(rig.state.limit, 120.0), "then the new one");
}

// openRTS's tone when the permitted speed shown rises (the real КЛУБ-У's and
// the БЛОК's, testers 2026-12-17): the notice tone once a rise; none at a
// fall, for a km/h or the curve's metres, during the start, at the ЭПК key
// turned in, nor beside Brakes.dll's own tone; Brakes.dll's rules none.
void test_rise_tone() {
    const auto ready = [](Rig& rig) {
        rig.track(1); // the ЭК: the route's limits count
        rig.limit = 60.0f * kmh;
        rig.run(25.0f); // past the start (20 s)
        rig.sounds.clear();
    };
    const auto told = [](const Rig& rig, const std::uint16_t code) { return " (" + std::to_string(rig.times(code)) + " tones)"; };
    {
        Rig rig;
        ready(rig);
        check(near(rig.state.drawn_permitted, 60.0), "the ЭК, the limit 60: permitted 60");
        rig.limit = 120.0f * kmh;
        rig.run(1.0f);
        check(near(rig.state.drawn_permitted, 120.0) && rig.times(3198) == 1, "a limit lifted: one tone" + told(rig, 3198));
        rig.run(5.0f);
        check(rig.times(3198) == 1, "and no more while it stays" + told(rig, 3198));
        rig.sounds.clear();
        rig.limit = 60.0f * kmh;
        rig.run(2.0f);
        rig.limit = 61.0f * kmh;
        rig.run(2.0f);
        check(rig.times(3198) == 0, "a fall, a rise of 1 km/h: none" + told(rig, 3198));
        rig.limit = 100.0f * kmh;
        rig.run(1.0f);
        check(rig.times(3198) == 1, "the next rise: its own tone" + told(rig, 3198));
    }
    {
        // Rising redraw after redraw (as САУТ's speed does, 10 km/h a
        // second): one rise.
        Rig rig;
        ready(rig);
        for (int v = 65; v <= 100; v += 5) {
            rig.limit = static_cast<float>(v) * kmh;
            rig.run(0.5f);
        }
        rig.run(1.0f);
        check(near(rig.state.drawn_permitted, 100.0) && rig.times(3198) == 1, "a rise over redraws in a row: one tone" + told(rig, 3198));
    }
    {
        // The curve to a КЖ's signal rising by its metres (rolling back):
        // none.
        Rig rig;
        rig.track(1);
        rig.signals = {KlubSignal{.distance = 300.0f, .aspect = {1, 0, 0, 0}, .flags = 1}};
        rig.run(25.0f);
        check(rig.state.signal.aspect[0] == 1 && near(rig.state.drawn_permitted, 24.0, 0.5), "КЖ, the curve: 24 at 300 m");
        rig.sounds.clear();
        rig.speed = -2.0f;
        rig.run(10.0f);
        check(rig.state.drawn_permitted > 25.0f && rig.times(3198) == 0, "the curve rising by its metres: none" + told(rig, 3198));
    }
    {
        // During the start (its 20 s test): none.
        Rig rig;
        rig.track(1);
        rig.limit = 60.0f * kmh;
        rig.run(5.0f);
        rig.sounds.clear();
        rig.limit = 120.0f * kmh;
        rig.run(20.0f);
        check(rig.times(3198) == 0, "a rise during the start: none" + told(rig, 3198));
    }
    {
        // The ЭПК key turned in (the speed shown from then): its own tone
        // alone.
        Rig rig;
        ready(rig);
        rig.epk_key_turned = true;
        rig.epk_key_to = false;
        rig.step();
        rig.epk_key = false;
        rig.run(1.0f);
        rig.limit = 120.0f * kmh;
        rig.run(1.0f);
        rig.sounds.clear();
        rig.epk_key_turned = true;
        rig.epk_key_to = true;
        rig.step();
        rig.epk_key = true;
        rig.run(2.0f);
        check(rig.times(3198) == 1, "the ЭПК key turned in: the key's tone alone" + told(rig, 3198));
    }
    {
        // A rising limit taken after the train's length: Brakes.dll's tone
        // tells it, no second one.
        Rig rig;
        rig.press(KlubKey::data);
        for (int i = 0; i < 3; ++i) rig.press(KlubKey::enter);
        rig.press(KlubKey::digit, 6);
        rig.press(KlubKey::enter);
        rig.press(KlubKey::enter);
        ready(rig);
        rig.limit = 120.0f * kmh;
        rig.speed = 10.0f;
        rig.run(12.0f);
        check(near(rig.state.limit, 120.0) && rig.times(3198) == 1, "a rising limit taken: one tone" + told(rig, 3198));
    }
    {
        // The БЛОК: its tone.
        Rig rig;
        rig.settings.setup = 7 | 8;
        ready(rig);
        rig.limit = 120.0f * kmh;
        rig.run(1.0f);
        check(rig.times(3196) == 1 && rig.times(3198) == 0, "the БЛОК: its tone 3196" + told(rig, 3196));
    }
    {
        // Brakes.dll's rules (the shadow against its golden runs): none.
        klub_real_rules() = false;
        Rig rig;
        ready(rig);
        rig.limit = 120.0f * kmh;
        rig.run(1.0f);
        check(rig.times(3198) == 0, "Brakes.dll's rules: none" + told(rig, 3198));
        klub_real_rules() = true;
    }
}

void test_kon() {
    Rig rig;
    rig.epk_key = false;
    rig.speed = 10.0f;
    rig.run(9.0f);
    check(!rig.out.vent, "КОН: not yet");
    rig.run(2.0f);
    check(rig.out.vent && (rig.state.device & klub_device::kon_vented), "moving with the ЭПК key off: КОН vents at 10 s");
}

// The ЭПК key turned off on the move four times in a row: the КОН vents at
// once (instruction Л230, testers 2026-12-10); a stand starts the count anew.
void test_kon_fourth_off() {
    Rig rig;
    rig.speed = 10.0f;
    const auto turn = [&](const bool to) {
        rig.epk_key_turned = true;
        rig.epk_key_to = to;
        rig.step();
        rig.epk_key = to;
        rig.run(1.0f);
    };
    for (int i = 0; i < 3; ++i) {
        turn(false);
        turn(true);
    }
    check(!rig.out.vent, "КОН: three turns off, not vented");
    turn(false);
    check(rig.out.vent && (rig.state.device & klub_device::kon_vented), "КОН: the fourth turn off vents at once");

    Rig stand;
    stand.speed = 10.0f;
    const auto turn_stand = [&](const bool to) {
        stand.epk_key_turned = true;
        stand.epk_key_to = to;
        stand.step();
        stand.epk_key = to;
        stand.run(1.0f);
    };
    for (int i = 0; i < 3; ++i) {
        turn_stand(false);
        turn_stand(true);
    }
    // A minute after the last turn off the count starts anew (testers
    // 2026-12-11); a stand alone does not clear it.
    stand.speed = 0.0f;
    stand.run(1.0f);
    stand.speed = 10.0f;
    stand.run(50.0f);
    turn_stand(false);
    check(stand.out.vent && (stand.state.device & klub_device::kon_vented), "КОН: a stand does not clear the count");

    Rig minute;
    minute.speed = 10.0f;
    const auto turn_minute = [&](const bool to) {
        minute.epk_key_turned = true;
        minute.epk_key_to = to;
        minute.step();
        minute.epk_key = to;
        minute.run(1.0f);
    };
    for (int i = 0; i < 3; ++i) {
        turn_minute(false);
        turn_minute(true);
    }
    minute.speed = 0.0f; // (no vigilance checks while the minute runs)
    minute.run(61.0f);
    minute.speed = 10.0f;
    turn_minute(false);
    check(!minute.out.vent, "КОН: a minute after the last turn off the count starts anew");
}

void test_unpowered() {
    Rig rig;
    rig.powered = false;
    rig.step();
    check(rig.heard(56), "unpowered with the ЭПК key on: the whistle at once");
    rig.run(6.0f);
    check(!rig.out.vent, "unpowered with the ЭПК key on: not yet");
    rig.run(2.0f);
    check(rig.out.vent, "the ЭПК vents 7 s on");
}

void test_commands() {
    Rig rig;
    rig.press(KlubKey::command);
    rig.press(KlubKey::digit, 7);
    rig.press(KlubKey::digit, 9);
    rig.press(KlubKey::digit, 9);
    rig.press(KlubKey::enter);
    rig.run(0.6f);
    check(!(rig.state.flags & f::white_799) && (rig.state.flags & f::white_entry) && rig.state.signal.aspect[0] != 2,
          "К 799: the speed asked first, not on white yet");
    rig.press(KlubKey::digit, 2);
    rig.press(KlubKey::digit, 5);
    rig.press(KlubKey::enter);
    rig.run(0.6f);
    check(rig.state.white_speed == 25 && rig.state.signal.aspect[0] == 2 && near(rig.state.permitted, 25.0),
          "К 799, 25: on white at 25");
    rig.press(KlubKey::mp);
    rig.run(0.6f);
    check(!(rig.state.flags & f::train_mode) && near(rig.state.permitted, 60.0), "the МП on Б: the shunting mode, 60");
}

// The testers' 2026-12-05 rules of the real КЛУБ-У.
// КЖ only to a train come in the train order: switched on before a
// prohibiting signal (a shunting one ahead) Б; after a Ж the КЖ is taken.
void test_train_order() {
    // A shunting signal (its SHUNTING head alone, flags 4) 100 m ahead, a
    // train signal at stop beyond it.
    const KlubSignal shunting{.distance = 100.0f, .aspect = {0, 0, 1, 0}, .flags = 4};
    const KlubSignal red{.distance = 300.0f, .aspect = {1, 0, 0, 0}, .flags = 1 | 4};
    {
        Rig rig;
        rig.signals = {red};
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 1, "switched on before a prohibiting train signal: КЖ (aspect " +
                                                   std::to_string(rig.state.signal.aspect[0]) + ")");
    }
    Rig rig;
    rig.signals = {shunting, red};
    rig.run(6.0f);
    check(!rig.state.train_order && rig.state.signal.aspect[0] == 2,
          "switched on before a shunting signal: Б (aspect " + std::to_string(rig.state.signal.aspect[0]) + ")");
    rig.signals = {KlubSignal{.distance = 1500.0f, .aspect = {4, 0, 0, 0}, .flags = 1}};
    rig.run(6.0f); // past the ALSN delay
    check(rig.state.train_order && rig.state.signal.aspect[0] == 4, "a Ж: in the train order");
    rig.signals = {shunting, red};
    rig.run(6.0f);
    check(rig.state.signal.aspect[0] == 1, "then a КЖ in the train order: taken, a shunting signal between");
    rig.powered = false;
    rig.run(0.5f);
    rig.powered = true;
    rig.run(6.0f);
    check(!rig.state.train_order && rig.state.signal.aspect[0] == 2, "switched off and on before the shunting signal: Б");
    // Brakes.dll's rules (the shadow): КЖ at once.
    klub_real_rules() = false;
    Rig old;
    old.signals = {shunting, red};
    old.run(6.0f);
    check(old.state.signal.aspect[0] == 1, "Brakes.dll's: КЖ at once");
    klub_real_rules() = true;
}

// The МП on З (and Ж): the shunting mode without Б first; its 60 whatever
// the ЭК's limits, no target shown.
void test_shunting_mode() {
    Rig rig;
    rig.track(1);
    rig.ek = {.given = true, .matched = true, .has_target = true, .distance = 1500.0f};
    rig.run(6.0f);
    check(rig.state.signal.aspect[0] == 7 && (rig.state.flags & f::train_mode), "З, the train mode");
    rig.press(KlubKey::mp);
    rig.run(0.6f);
    check(!(rig.state.flags & f::train_mode), "the МП on З: the shunting mode");
    rig.limit = 43.0f * kmh;
    rig.next_limit = 25.0f * kmh;
    rig.next_distance = 200.0f;
    rig.run(0.6f);
    check(near(rig.state.permitted, 60.0), "shunting with a track entered: 60 (" + std::to_string(rig.state.permitted) + ")");
    check(rig.state.target_distance >= 2000.0f, "no target shown");
    rig.press(KlubKey::mp);
    rig.run(0.6f);
    check(rig.state.flags & f::train_mode, "the МП again: the train mode");
    Rig yellow;
    yellow.signals = {KlubSignal{.distance = 1500.0f, .aspect = {4, 0, 0, 0}, .flags = 1}};
    yellow.run(6.0f);
    yellow.press(KlubKey::mp);
    yellow.run(0.6f);
    check(!(yellow.state.flags & f::train_mode), "the МП on Ж: the shunting mode");
    Rig red;
    red.signals = {KlubSignal{.distance = 300.0f, .aspect = {1, 0, 0, 0}, .flags = 1}};
    red.run(6.0f);
    red.press(KlubKey::mp);
    red.run(0.6f);
    check(red.state.flags & f::train_mode, "the МП on КЖ: refused");
}

// An engine coupled behind another train (testers 2026-12-17: a ЭП20 shunted
// up to a train standing at a red, coupled to its last car; in the train
// mode its БЛОК showed КЖ and refused double traction). The codes come from
// the signal's end of the block, and the first wheels they meet shunt them:
// behind cars none reaches the engine, in the shunting mode and in РДТ the
// real КЛУБ-У and БЛОК take none; РДТ (the МП with the РБ held, standing)
// from the shunting mode too, never on КЖ or К.
void test_coupled_behind_a_train() {
    namespace d = klub_device;
    const KlubSignal red_far{.distance = 800.0f, .aspect = {1, 0, 0, 0}, .flags = 1};
    const KlubSignal red_near{.distance = 20.0f, .aspect = {1, 0, 0, 0}, .flags = 1};
    // The testers' way, the КЛУБ-У's and the БЛОК's: shunting up to the
    // train (the red beyond it in the arrays), coupled, the train mode, РДТ.
    for (const std::uint32_t setup : {7u, 15u}) {
        const std::string which = (setup & 8) ? " (БЛОК)" : " (КЛУБ-У)";
        Rig rig;
        rig.settings.setup = setup;
        rig.signals = {};
        rig.run(6.0f);
        rig.press(KlubKey::mp);
        rig.run(0.6f);
        check(!(rig.state.flags & f::train_mode), "Б: the shunting mode" + which);
        rig.signals = {red_far};
        rig.speed = 3.0f;
        rig.run(20.0f);
        rig.speed = 0.0f;
        rig.run(1.0f);
        check(rig.state.signal.aspect[0] == 2 && !(rig.state.device & d::after_kzh),
              "shunting up to the train: no codes taken, no КЖ kept" + which);
        rig.cars_ahead = true;
        rig.signals = {red_near};
        rig.press(KlubKey::mp);
        rig.run(6.0f);
        check((rig.state.flags & f::train_mode) && rig.state.signal.aspect[0] == 2 && rig.state.permitted > 0.0f,
              "coupled behind the cars, the train mode: Б, not КЖ (aspect " + std::to_string(rig.state.signal.aspect[0]) + ")" + which);
        rig.rb_held = true;
        rig.press(KlubKey::mp);
        rig.rb_held = false;
        rig.run(1.0f);
        check((rig.state.flags & f::double_traction) && (rig.state.flags & f::train_mode) && rig.state.signal.aspect[0] == 2,
              "then the МП with the РБ held: РДТ on Б" + which);
    }
    // A КЖ taken leading, then coupled behind cars with that red ahead: no
    // code, so К after the КЖ (the usual rule), not the КЖ kept until the
    // red is passed. РДТ refused on К; the ВК with the РБ gives Б, then РДТ,
    // the КЖ forgotten.
    {
        Rig rig;
        rig.signals = {red_far};
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 1, "leading, a red ahead: КЖ");
        rig.cars_ahead = true;
        rig.signals = {red_near};
        rig.run(6.0f);
        const auto aspect = rig.state.signal.aspect[0];
        check(aspect == 0 || aspect == 8, "coupled behind cars after a КЖ: no codes, К (aspect " + std::to_string(aspect) + ")");
        rig.rb_held = true;
        rig.press(KlubKey::mp);
        rig.run(0.6f);
        check(!(rig.state.flags & f::double_traction), "РДТ on К: refused");
        rig.press(KlubKey::vk);
        rig.run(0.6f);
        check(rig.state.signal.aspect[0] == 2, "the ВК with the РБ on К: Б");
        rig.press(KlubKey::mp);
        rig.rb_held = false;
        rig.run(6.0f);
        check((rig.state.flags & f::double_traction) && rig.state.signal.aspect[0] == 2 && !(rig.state.device & d::after_kzh),
              "then the МП with the РБ: РДТ, Б, the КЖ forgotten (aspect " + std::to_string(rig.state.signal.aspect[0]) + ")");
    }
    // Leading on КЖ: РДТ refused (the real КЛУБ-У, the БЛОК); Brakes.dll's
    // takes it on any aspect.
    {
        Rig rig;
        rig.signals = {KlubSignal{.distance = 300.0f, .aspect = {1, 0, 0, 0}, .flags = 1}};
        rig.run(6.0f);
        rig.rb_held = true;
        rig.press(KlubKey::mp);
        rig.run(0.6f);
        check(!(rig.state.flags & f::double_traction) && (rig.state.flags & f::train_mode) && rig.state.signal.aspect[0] == 1,
              "the МП with the РБ on КЖ: no РДТ");
        klub_real_rules() = false;
        Rig old;
        old.signals = rig.signals;
        old.run(6.0f);
        old.rb_held = true;
        old.press(KlubKey::mp);
        old.run(0.6f);
        check(old.state.flags & f::double_traction, "Brakes.dll's: РДТ on КЖ too");
        // Its shunting mode takes the codes on: the КЖ kept.
        Rig shunting;
        shunting.signals = {};
        shunting.run(6.0f);
        shunting.press(KlubKey::mp);
        shunting.signals = {red_far};
        shunting.run(6.0f);
        check(!(shunting.state.flags & f::train_mode) && (shunting.state.device & d::after_kzh),
              "Brakes.dll's: codes taken in the shunting mode");
        klub_real_rules() = true;
    }
    // РДТ from the shunting mode on a leading engine: no codes, Б; out of it
    // (the МП: the shunting mode, Brakes.dll's way) and the train mode
    // again, the codes back.
    {
        Rig rig; // З ahead
        rig.run(6.0f);
        rig.press(KlubKey::mp);
        rig.run(0.6f);
        rig.rb_held = true;
        rig.press(KlubKey::mp);
        rig.rb_held = false;
        rig.run(6.0f);
        check((rig.state.flags & f::double_traction) && (rig.state.flags & f::train_mode) && rig.state.signal.aspect[0] == 2,
              "the МП with the РБ in the shunting mode: РДТ, Б without codes (aspect " + std::to_string(rig.state.signal.aspect[0]) + ")");
        rig.press(KlubKey::mp);
        rig.run(0.6f);
        check(!(rig.state.flags & f::double_traction) && !(rig.state.flags & f::train_mode), "the МП in РДТ: the shunting mode");
        rig.press(KlubKey::mp);
        rig.run(6.0f);
        check((rig.state.flags & f::train_mode) && rig.state.signal.aspect[0] == 7, "the train mode again: З");
    }
}

// A red beyond the signal ahead (testers 2026-12-17: a short block past a
// yellow, the train came to the yellow at 60 and the red after it was
// nearer than the КЖ's curve needs): on Ж in the ЭК mode the stop curve to
// it too, at the same 0.08 km/h a metre, whichever is lower. A block of
// 750 m and more changes nothing; neither do Brakes.dll's rules nor the
// КЛУБ without the ЭК (no signal's distance known). Since 2026-12-21
// (testers: the КЛУБ does not see past its target) the signal beyond is
// taken as closed whatever it shows, so a red that clears changes nothing
// until К282 is entered (the old test had the yellow's curve back at once).
void test_red_beyond_short_block() {
    const KlubSignal green{.distance = 3000.0f, .aspect = {7, 0, 0, 0}, .flags = 1};
    // A yellow `yellow` m ahead, a red `block` m past it, a green further.
    const auto line = [&](const float yellow, const float block) {
        return std::vector<KlubSignal>{KlubSignal{.distance = yellow, .aspect = {3, 0, 0, 0}, .flags = 1},
                                       KlubSignal{.distance = yellow + block, .aspect = {1, 0, 0, 0}, .flags = 1}, green};
    };
    const auto why = [](const Rig& rig) { return static_cast<KlubWhy>(rig.state.why); };
    const auto permitted = [](const Rig& rig) { return " (permitted " + std::to_string(rig.state.permitted) + ")"; };
    {
        // A 300 m block past the yellow.
        Rig rig;
        rig.track(1);
        rig.signals = line(600.0f, 300.0f);
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 3 && near(rig.state.stop_beyond, 900.0), "Ж, the red 900 m ahead");
        check(near(rig.state.permitted, 72.0, 0.05) && why(rig) == KlubWhy::curve_stop_beyond,
              "a short block: the red's curve, 0.08 a metre over 900 m (72), not the yellow's 108" + permitted(rig));
        rig.signals = line(100.0f, 300.0f);
        rig.step();
        check(near(rig.state.permitted, 32.0, 0.05), "100 m before the yellow: 32" + permitted(rig));
        rig.signals = line(1.0f, 300.0f);
        rig.step();
        check(near(rig.state.permitted, 24.08, 0.05), "at the yellow: 24, under its 60" + permitted(rig));
        // Past it the КЖ's curve goes on from there: Ж still (the ALSN's
        // delay) with the red the target, then КЖ.
        rig.signals = {KlubSignal{.distance = 300.0f, .aspect = {1, 0, 0, 0}, .flags = 1}, green};
        rig.step();
        check(rig.state.signal.aspect[0] == 3 && near(rig.state.permitted, 24.0, 0.05), "past the yellow, Ж held: 24 to the red" + permitted(rig));
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 1 && near(rig.state.permitted, 24.0, 0.05), "КЖ: its curve, 24" + permitted(rig));
    }
    {
        // A block of 800 m: the yellow's curve as before, 60 at the yellow.
        Rig rig;
        rig.track(1);
        rig.signals = line(600.0f, 800.0f);
        rig.run(6.0f);
        check(near(rig.state.permitted, 108.0, 0.05) && why(rig) == KlubWhy::curve_signal, "a long block: the yellow's curve, 108" + permitted(rig));
        rig.signals = line(1.0f, 800.0f);
        rig.step();
        check(near(rig.state.permitted, 60.08, 0.05) && why(rig) == KlubWhy::curve_signal, "a long block: 60 at the yellow" + permitted(rig));
    }
    {
        // The map's target found in the array by its unit: the red's metres
        // past it from the map's distance; one the array has not: nothing
        // beyond.
        Rig rig;
        rig.track(1);
        rig.signals = line(600.0f, 300.0f);
        rig.signals[0].unit = 7;
        rig.signals[1].unit = 8;
        rig.ek = {.given = true, .matched = true, .has_target = true, .distance = 550.0f, .unit = 7};
        rig.run(6.0f);
        check(near(rig.state.permitted, 68.0, 0.05) && why(rig) == KlubWhy::curve_stop_beyond,
              "the map's target at 550 m, the red 300 m past it: 68" + permitted(rig));
        rig.ek.unit = 9;
        rig.step();
        check(rig.state.stop_beyond < 0.0f && near(rig.state.permitted, 104.0, 0.05), "the map's target not in the array: the yellow's curve" + permitted(rig));
    }
    {
        // Brakes.dll's rules (the shadow against its golden runs): as before.
        klub_real_rules() = false;
        Rig rig;
        rig.track(1);
        rig.signals = line(600.0f, 300.0f);
        rig.run(6.0f);
        check(rig.state.stop_beyond < 0.0f && near(rig.state.permitted, 108.0, 0.05), "Brakes.dll's rules: the yellow's curve" + permitted(rig));
        klub_real_rules() = true;
    }
    {
        // Without the ЭК: KLUB_YLSPD at KLUB_BLUCH, as before.
        Rig rig;
        rig.signals = line(600.0f, 300.0f);
        rig.run(6.0f);
        check(near(rig.state.permitted, 120.0) && why(rig) != KlubWhy::curve_stop_beyond, "without the ЭК: as before" + permitted(rig));
    }
    {
        // The red cleared: not seen, the stop curve to it stays, no tone
        // (testers 2026-12-21; before, the yellow's 68 with the rise's tone).
        Rig rig;
        rig.track(1);
        rig.signals = line(100.0f, 300.0f);
        rig.run(25.0f); // past the start (20 s)
        check(near(rig.state.drawn_permitted, 32.0, 0.5), "the red's curve shown: 32");
        rig.sounds.clear();
        rig.signals[1].aspect[0] = 3;
        rig.run(2.0f);
        check(near(rig.state.drawn_permitted, 32.0, 0.5) && rig.times(3198) == 0 && why(rig) == KlubWhy::curve_stop_beyond,
              "the red cleared: not seen, still 32, no tone (" + std::to_string(rig.times(3198)) + ")" + permitted(rig));
    }
}

// К N ВВОД.
void command(Rig& rig, const unsigned number) {
    rig.press(KlubKey::command);
    const auto digits = std::to_string(number);
    for (const char c : digits) rig.press(KlubKey::digit, static_cast<std::uint8_t>(c - '0'));
    rig.press(KlubKey::enter);
}

// The КЛУБ does not see past its target (testers 2026-12-21): on Ж the
// signal beyond the yellow one is taken as closed whatever it shows (two
// yellows with the top one blinking and the next signal open give Ж too);
// К282 (the driver knows it is open) lifts the stop curve to it until the
// yellow is passed or the code is not Ж. Entered with that signal closed
// after all, the КЖ past the yellow brakes the train hard: the driver's
// fault, as on the real КЛУБ-У. Not on З.
void test_signal_beyond_taken_closed() {
    const KlubSignal green{.distance = 3000.0f, .aspect = {7, 0, 0, 0}, .flags = 1};
    // A yellow `yellow` m ahead, the next signal `block` m past it showing `beyond`.
    const auto line = [&](const float yellow, const float block, const std::uint32_t beyond) {
        return std::vector<KlubSignal>{KlubSignal{.distance = yellow, .aspect = {3, 0, 0, 0}, .flags = 1},
                                       KlubSignal{.distance = yellow + block, .aspect = {beyond, 0, 0, 0}, .flags = 1}, green};
    };
    const auto why = [](const Rig& rig) { return static_cast<KlubWhy>(rig.state.why); };
    const auto permitted = [](const Rig& rig) { return " (permitted " + std::to_string(rig.state.permitted) + ")"; };
    {
        // Open beyond (Ж on two yellows, the next signal green): the stop
        // curve to it all the same.
        Rig rig;
        rig.track(1);
        rig.signals = line(600.0f, 300.0f, 7);
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 3 && near(rig.state.stop_beyond, 900.0) && near(rig.state.permitted, 72.0, 0.05) &&
                  why(rig) == KlubWhy::curve_stop_beyond,
              "Ж, the signal beyond open: taken as closed, 72 over 900 m" + permitted(rig));
        // К282: the yellow's own curve.
        command(rig, 282);
        rig.run(0.1f);
        check(rig.state.k282 && near(rig.state.permitted, 108.0, 0.05) && why(rig) == KlubWhy::curve_signal,
              "К282: no stop before the signal beyond, the yellow's 108" + permitted(rig));
        // Up to the yellow and past it: К282 over, the next one's beyond
        // (the green) taken as closed in its turn while Ж is held.
        rig.signals = line(1.0f, 300.0f, 7);
        rig.step();
        check(rig.state.k282, "К282 kept up to the yellow");
        rig.signals = {KlubSignal{.distance = 299.0f, .aspect = {3, 0, 0, 0}, .flags = 1}, green};
        rig.step();
        check(!rig.state.k282, "past the yellow: К282 over");
    }
    {
        // К282 with the signal beyond closed after all: past the yellow the
        // red is the target, its curve at once (24 at 300 m), КЖ then.
        Rig rig;
        rig.track(1);
        rig.signals = line(600.0f, 300.0f, 1);
        rig.run(6.0f);
        command(rig, 282);
        rig.run(0.1f);
        check(rig.state.k282 && near(rig.state.permitted, 108.0, 0.05), "К282 before a red beyond: the yellow's 108" + permitted(rig));
        rig.signals = line(1.0f, 300.0f, 1);
        rig.step();
        check(near(rig.state.permitted, 60.08, 0.05), "at the yellow: 60" + permitted(rig));
        rig.signals = {KlubSignal{.distance = 300.0f, .aspect = {1, 0, 0, 0}, .flags = 1}, green};
        rig.step();
        check(!rig.state.k282 && near(rig.state.permitted, 24.0, 0.05), "past it: the red's curve at once, 24" + permitted(rig));
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 1 && near(rig.state.permitted, 24.0, 0.05), "КЖ: 24" + permitted(rig));
    }
    {
        // Not on З; the code turning З lets К282 go.
        Rig rig;
        rig.track(1);
        rig.signals = {KlubSignal{.distance = 600.0f, .aspect = {7, 0, 0, 0}, .flags = 1}, green};
        rig.run(6.0f);
        command(rig, 282);
        check(!rig.state.k282, "К282 on З: not taken");
        rig.signals = line(600.0f, 300.0f, 7);
        rig.run(6.0f);
        command(rig, 282);
        check(rig.state.k282, "К282 on Ж: taken");
        rig.signals[0].aspect[0] = 7;
        rig.run(6.0f);
        check(!rig.state.k282, "the code З: К282 over");
    }
    {
        // Brakes.dll's rules: К282 is no command of theirs.
        klub_real_rules() = false;
        Rig rig;
        rig.track(1);
        rig.signals = line(600.0f, 300.0f, 7);
        rig.run(6.0f);
        command(rig, 282);
        check(!rig.state.k282 && near(rig.state.permitted, 108.0, 0.05), "Brakes.dll's rules: the yellow's curve, no К282" + permitted(rig));
        klub_real_rules() = true;
    }
}

// К1 (testers 2026-12-23): each one counted for the map to take or refuse
// (KlubState::branch_entries, the ЭК onto the next line at a fork); the
// screen as it was, no other command taken for it.
void test_k1_counted() {
    Rig rig;
    rig.track(1);
    rig.run(1.0f);
    constexpr std::uint32_t modes = f::command_mode | f::train_mode | f::white_799 | f::white_809 | f::white_entry | f::track_entry | f::right_entry;
    const auto flags = rig.state.flags & modes;
    command(rig, 1);
    command(rig, 1);
    rig.run(0.6f);
    check(rig.state.branch_entries == 2 && (rig.state.flags & modes) == flags && (rig.state.track & 0x7Fu) == 1,
          "К1 twice: counted twice, the track and the modes kept");
}

// КЖ without the ЭК (testers 2026-12-21): the train stood, permitted 0 until
// the signal opens or a track number is entered; on the move as before (60,
// 20 towards the end of KLUB_BLUCH). Once stood it holds, the train moving
// or not; the ВК's 20 still lets it on.
void test_kzh_standing_without_ek() {
    const auto why = [](const Rig& rig) { return static_cast<KlubWhy>(rig.state.why); };
    const auto permitted = [](const Rig& rig) { return " (permitted " + std::to_string(rig.state.permitted) + ")"; };
    const KlubSignal kzh{.distance = 500.0f, .aspect = {1, 0, 0, 0}, .flags = 1};
    {
        Rig rig;
        rig.signals = {kzh};
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 1 && rig.state.permitted == 0.0f && why(rig) == KlubWhy::kzh_standing,
              "КЖ without the ЭК, standing: 0" + permitted(rig));
        rig.speed = 1.0f;
        rig.run(1.0f);
        check(rig.state.permitted == 0.0f, "moving off without leave: still 0" + permitted(rig));
        rig.speed = 0.0f;
        rig.signals = {KlubSignal{.distance = 495.0f, .aspect = {3, 0, 0, 0}, .flags = 1}};
        rig.run(6.0f);
        check(rig.state.signal.aspect[0] == 3 && rig.state.permitted > 0.0f && rig.state.kzh_stand == 0, "the signal opened (Ж): let go" + permitted(rig));
    }
    {
        // On the move: 60, as before; stopping: 0.
        Rig rig;
        rig.speed = 10.0f;
        rig.signals = {KlubSignal{.distance = 3000.0f, .aspect = {1, 0, 0, 0}, .flags = 1}};
        rig.run(6.0f);
        check(near(rig.state.permitted, 60.0) && why(rig) == KlubWhy::red_yellow, "КЖ without the ЭК on the move: 60" + permitted(rig));
        rig.speed = 0.0f;
        rig.step();
        check(rig.state.permitted == 0.0f, "stopped: 0" + permitted(rig));
    }
    {
        // A track entered the map has: the ЭК's curve to the signal (500 m: 40).
        Rig rig;
        rig.signals = {kzh};
        rig.run(6.0f);
        rig.track(1);
        rig.run(0.1f);
        check(klub_ek(rig.state) && near(rig.state.permitted, 40.0, 0.1), "a track entered: the ЭК's curve, 40" + permitted(rig));
        // One the map has nothing for: let go all the same, КЖ's 60.
        Rig off;
        off.signals = {kzh};
        off.ek = {.given = true, .matched = false};
        off.run(6.0f);
        check(off.state.permitted == 0.0f, "без ЭК: 0" + permitted(off));
        off.track(7);
        off.run(0.1f);
        check(!klub_ek(off.state) && off.state.kzh_stand == 2 && near(off.state.permitted, 60.0), "a track the map has not: let go, 60" + permitted(off));
    }
    {
        // The ВК standing: 20.
        Rig rig;
        rig.signals = {kzh};
        rig.run(6.0f);
        rig.press(KlubKey::vk);
        rig.run(0.1f);
        check(near(rig.state.permitted, 20.0) && why(rig) == KlubWhy::button_20, "the ВК: 20" + permitted(rig));
    }
    {
        // Brakes.dll's rules: 60.
        klub_real_rules() = false;
        Rig rig;
        rig.signals = {kzh};
        rig.run(6.0f);
        check(near(rig.state.permitted, 60.0), "Brakes.dll's rules: 60 standing" + permitted(rig));
        klub_real_rules() = true;
    }
}

// Б after Ж (testers 2026-12-21): no code told the КЛУБ the signal ahead is
// open, so it has a stop curve, open or not: in the ЭК mode to the signal
// (0.08 km/h a metre, 10 at least), without the ЭК as at КЖ (60 at most, 20
// towards the end of KLUB_BLUCH). К280 or the keypad's ОТПР lifts it until
// the signal is passed or a code comes. Б after З has none.
void test_white_after_yellow() {
    const auto why = [](const Rig& rig) { return static_cast<KlubWhy>(rig.state.why); };
    const auto permitted = [](const Rig& rig) { return " (permitted " + std::to_string(rig.state.permitted) + ")"; };
    // A signal `metres` ahead without codes (a track not coded), another past it.
    const auto uncoded = [](const float metres) {
        return std::vector<KlubSignal>{KlubSignal{.distance = metres, .aspect = {8, 0, 0, 0}, .flags = 1},
                                       KlubSignal{.distance = metres + 1500.0f, .aspect = {8, 0, 0, 0}, .flags = 1}};
    };
    const auto after_yellow = [&](Rig& rig, const float metres) {
        rig.signals = {KlubSignal{.distance = 1500.0f, .aspect = {3, 0, 0, 0}, .flags = 1}};
        rig.run(6.0f);
        rig.signals = uncoded(metres);
        rig.run(6.0f);
    };
    {
        Rig rig;
        rig.track(1);
        after_yellow(rig, 300.0f);
        check(rig.state.signal.aspect[0] == 2 && rig.state.after_yellow && near(rig.state.permitted, 24.0, 0.05) &&
                  why(rig) == KlubWhy::curve_white_after_yellow,
              "Б after Ж, the ЭК: the stop curve to the signal, 24 at 300 m" + permitted(rig));
        rig.signals = uncoded(100.0f);
        rig.step();
        check(near(rig.state.permitted, 10.0, 0.05), "10 at least" + permitted(rig));
        // К280: lifted (Б's own start speed, 43 standing).
        command(rig, 280);
        rig.run(0.6f);
        check(rig.state.k280 && near(rig.state.permitted, 43.0, 0.05), "К280: no stop curve, Б's 43" + permitted(rig));
        // Past the signal, no code yet: К280 over, the next one's curve.
        rig.signals = {KlubSignal{.distance = 1.0f, .aspect = {8, 0, 0, 0}, .flags = 1},
                       KlubSignal{.distance = 301.0f, .aspect = {8, 0, 0, 0}, .flags = 1}};
        rig.step();
        rig.signals = {KlubSignal{.distance = 300.0f, .aspect = {8, 0, 0, 0}, .flags = 1}};
        rig.step();
        check(!rig.state.k280 && near(rig.state.permitted, 24.0, 0.05), "past it, still no code: К280 over, 24 to the next" + permitted(rig));
        // A code: over.
        rig.signals = {KlubSignal{.distance = 1500.0f, .aspect = {7, 0, 0, 0}, .flags = 1}};
        rig.run(6.0f);
        check(!rig.state.after_yellow && rig.state.signal.aspect[0] == 7, "З: Б after Ж over");
    }
    {
        // The keypad's ОТПР: the same.
        Rig rig;
        rig.track(1);
        after_yellow(rig, 300.0f);
        rig.sounds.clear();
        rig.press(KlubKey::departure);
        rig.run(0.6f);
        check(rig.state.k280 && near(rig.state.permitted, 43.0, 0.05) && rig.heard(3199), "ОТПР: as К280, its tone" + permitted(rig));
        // Not on Б after З: nothing to lift, no tone.
        Rig green;
        green.track(1);
        green.signals = uncoded(300.0f);
        green.run(6.0f);
        green.sounds.clear();
        green.press(KlubKey::departure);
        check(!green.state.k280 && !green.heard(3199) && near(green.state.permitted, 43.0, 0.05), "Б after З: no curve, ОТПР does nothing" + permitted(green));
    }
    {
        // Without the ЭК: 60 at most, 20 towards the end of KLUB_BLUCH
        // (1000 m) run since Б came.
        Rig rig;
        after_yellow(rig, 3000.0f);
        rig.speed = 15.0f;
        rig.run(1.0f);
        check(rig.state.permitted <= 60.01f && rig.state.after_yellow, "without the ЭК: 60 at most" + permitted(rig));
        rig.run(54.0f); // some 825 m since Б
        const double left = 1000.0 - rig.state.yellow_run;
        check(near(rig.state.permitted, 20.0 + 0.08 * left, 0.5) && why(rig) == KlubWhy::white_after_yellow,
              "without the ЭК: 20 + 0.08 a metre to the block's end" + permitted(rig));
        rig.run(20.0f);
        check(near(rig.state.permitted, 20.0, 0.05), "past the block's end: 20" + permitted(rig));
        command(rig, 280);
        rig.run(0.6f);
        check(rig.state.k280 && rig.state.permitted > 40.0f, "К280: lifted" + permitted(rig));
    }
    {
        // Brakes.dll's rules: none.
        klub_real_rules() = false;
        Rig rig;
        rig.track(1);
        after_yellow(rig, 300.0f);
        check(!rig.state.after_yellow && near(rig.state.permitted, 43.0, 0.05), "Brakes.dll's rules: Б's 43" + permitted(rig));
        klub_real_rules() = true;
    }
}

// The acceleration shown: + speeding up the way the cab faces.
void test_acceleration_sign() {
    Rig rig;
    rig.run(25.0f);
    auto state = rig.state;
    state.redraw = 0.0f;
    state.powered_time = 30.0f;
    KlubScreenInputs in;
    in.acceleration = -0.5f; // the car's: speeding up towards its back
    in.direction = -1;       // the cab facing the car's back
    in.working_cab = true;
    KlubScreen screen;
    draw_klub(state, rig.settings, in, screen);
    check(screen.bil[18].text == u"0.5", "from the cab facing the car's back, speeding up: +0.5");
    in.direction = 1;
    draw_klub(state, rig.settings, in, screen);
    check(screen.bil[18].text == u"-0.5", "from the front cab the same: -0.5");
}

} // namespace

int main() {
    test_aspect_delay();
    test_distance_marker_white();
    test_curve_with_the_ek();
    test_electronic_map();
    test_track_waits_for_its_sign();
    test_sign_by_direction();
    test_objects_line();
    test_without_the_ek();
    test_vigilance();
    test_saut_service_braking();
    test_own_limit_clears();
    test_kzh_then_white_is_red();
    test_frequency();
    test_rising_limit_waits();
    test_rise_tone();
    test_kon();
    test_kon_fourth_off();
    test_unpowered();
    test_commands();
    test_train_order();
    test_shunting_mode();
    test_coupled_behind_a_train();
    test_red_beyond_short_block();
    test_signal_beyond_taken_closed();
    test_k1_counted();
    test_kzh_standing_without_ek();
    test_white_after_yellow();
    test_acceleration_sign();
    test_arabic_numerals();
    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "klub: ok\n";
    return 0;
}
