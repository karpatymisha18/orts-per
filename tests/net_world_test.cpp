// A snapshot in openRTS terms on a synthetic track (docs/net.md): distances
// along the track, junctions set the server's way, a train's front from the
// rear end RTS gives, and a remote train drawn one interval behind.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>
#include <iostream>
#include <memory>
#include <string>

#include <openrts/formats/track_database.hpp>
#include <openrts/formats/track_sections.hpp>
#include <openrts/net/world.hpp>
#include <openrts/formats/rolling_stock.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/train.hpp>

namespace {

using namespace openrts;
using simulation::TrackLocation;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

bool near(const double a, const double b, const double tolerance = 1e-2) { return std::abs(a - b) <= tolerance; }

const char* sections_text = R"(SIMISA@@@@@@@@@@JINX0T0t______
_INFO ( header )
TrackSections ( 1
    TrackSection ( 1 SectionSize ( 1.5 100 ) )
)
TrackShapes ( 1
    TrackShape ( 7
        FileName ( Switch.s )
        NumPaths ( 2 )
        MainRoute ( 0 )
        ClearanceDist ( 25 )
        SectionIdx ( 1 0 0 0 0 1 )
        SectionIdx ( 1 1.5 0 0.1 0 1 )
    )
)
)";

std::string section(const double x, const double z) {
    return "1 0 0 0 0 1 1 00 0 0 " + std::to_string(x) + " 0 " + std::to_string(z) + " 0 0 0 ";
}

std::string pin(const int node, const int direction) {
    return "TrPin ( " + std::to_string(node) + " " + std::to_string(direction) + " ) ";
}

std::string vector_node(const int index, const std::string& sections, const std::string& pins) {
    return "TrackNode ( " + std::to_string(index) + " TrVectorNode ( TrVectorSections ( 1 " + sections + ") ) TrPins ( 1 1 " +
           pins + ") )\n";
}

// end 10 - [1: 100 m] - junction 20; branch 0 -> [2] -> end 11; branch 1 -> [3] -> end 12.
std::unique_ptr<simulation::TrackNetwork> switch_track() {
    const std::string nodes =
        vector_node(1, section(0, 0), pin(10, 1) + pin(20, 1)) +
        "TrackNode ( 20 TrJunctionNode ( 0 7 0 ) UiD ( 0 0 55 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 2 " + pin(1, 0) + pin(2, 1) +
        pin(3, 1) + ") )\n" + vector_node(2, section(0, 100), pin(20, 0) + pin(11, 1)) +
        vector_node(3, section(1.5, 100), pin(20, 0) + pin(12, 1)) +
        "TrackNode ( 10 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(1, 1) + ") )\n" +
        "TrackNode ( 11 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(2, 0) + ") )\n" +
        "TrackNode ( 12 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(3, 0) + ") )\n";
    const std::string tdb = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 20\n" + nodes +
                            ") TrItemTable ( 0\n) )\n";
    auto sections = formats::parse_track_sections(sections_text);
    auto db = formats::parse_track_database(tdb);
    check(sections.ok() && db.ok(), "synthetic track parses");
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(sections));
}

void distances() {
    auto net = switch_track();
    const TrackLocation from{1, 10.0, true};
    const auto ahead = net::track_distance(*net, from, {1, 60.0, true}, 300.0);
    check(ahead && near(*ahead, 50.0), "ahead on the same node");
    const auto behind = net::track_distance(*net, from, {1, 5.0, true}, 300.0);
    check(behind && near(*behind, -5.0), "behind on the same node");
    const auto across = net::track_distance(*net, from, {2, 30.0, true}, 300.0);
    check(across && near(*across, 120.0, 0.05), "across the junction on its branch");
    check(!net::track_distance(*net, from, {3, 30.0, true}, 300.0), "not the branch the junction is not set to");
    check(!net::track_distance(*net, from, {1, 60.0, false}, 300.0), "not a place facing the other way");
    check(!net::track_distance(*net, from, {2, 30.0, true}, 50.0), "nothing past the limit");

    // The server's junction position, even where this side holds it.
    check(net::set_junction(*net, {19, 1, 0}), "junction index 19 is node 20");
    const auto branch = net::track_distance(*net, from, {3, 30.0, true}, 300.0);
    check(branch && near(*branch, 120.0, 0.05), "across the junction after the server threw it");
    check(!net::set_junction(*net, {0, 0, 0}), "node 1 is no junction");
    check(!net::set_junction(*net, {19, 5, 0}), "no such branch");
}

void front() {
    auto net = switch_track();
    net::SnapshotTrain train;
    net::TrainCar car;
    car.length = 16.0f;
    train.cars = {car, car};
    net::TrainPos pos;
    pos.node = 1;
    pos.offset = 20.0f;
    pos.direction = 0;
    pos.cars = {{24.15, 0.0f, 0.0f}, {8.05, 0.0f, 0.0f}};
    train.pos = pos;
    const auto front = net::train_front(*net, train);
    check(front && front->node == 1 && near(front->offset, 52.15) && front->forward, "the front 32.15 m ahead of the rear");
    train.pos->direction = 1;
    train.pos->offset = 60.0f;
    const auto back = net::train_front(*net, train);
    check(back && near(back->offset, 27.85) && !back->forward, "facing against the node");
    train.pos->offset = 20.0f;
    check(!net::train_front(*net, train), "the track ends before the front");
}

void motion() {
    auto net = switch_track();
    net::RemoteMotion m;
    check(!m.at(*net, 0.0), "nothing before the first position");
    m.add(*net, 0.0, {1, 10.0, true}, 10.0f);
    m.add(*net, 1.5, {1, 25.0, true}, 10.0f);
    m.add(*net, 3.0, {1, 40.0, true}, 10.0f);
    check(near(m.delay(), 1.5 + net::RemoteMotion::margin), "the interval is the senders' 1.5 s, with a margin");
    // Drawn one delay behind: at 2.25 s + delay the train is where it was at 2.25 s.
    const auto at = m.at(*net, 2.25 + m.delay());
    check(at && near(at->offset, 32.5), "interpolated between two positions");
    check(near(m.speed_at(2.25 + m.delay()), 10.0f), "the speed between them");
    // Past the last position: on for at most one interval.
    const auto later = m.at(*net, 4.5 + m.delay());
    check(later && near(later->offset, 55.0), "on at the last speed for one interval");
    m.stand(6.0);
    const auto stood = m.at(*net, 9.0);
    check(stood && near(stood->offset, 40.0), "a standing train stays where it was last");
    // A steady 10 m/s whose packages come early and late (±0.25 s): drawn
    // at about 10 m/s all the way, not sped up and slowed down by the
    // arrival times (testers 2026-11-21: 74..98 km/h at 86).
    net::RemoteMotion jitter;
    jitter.add(*net, 0.0, {1, 10.0, true}, 10.0f);
    jitter.add(*net, 1.75, {1, 25.0, true}, 10.0f);
    jitter.add(*net, 2.8, {1, 40.0, true}, 10.0f);
    jitter.add(*net, 4.75, {1, 55.0, true}, 10.0f);
    float slowest = 100.0f, fastest = 0.0f;
    for (double t = 0.3; t < 4.2; t += 0.1) {
        const float v = jitter.speed_at(t + jitter.delay());
        slowest = (std::min)(slowest, v);
        fastest = (std::max)(fastest, v);
    }
    check(slowest > 8.8f && fastest < 11.2f, "packages early and late: the speed drawn stays near the train's (" + std::to_string(slowest) + ".." +
                                                std::to_string(fastest) + ")");
    // Starting off: 0 m/s at the first position, 10 m/s 7.5 m on, 1.5 s
    // later. The speed rises from 0 without a jump.
    net::RemoteMotion start;
    start.add(*net, 0.0, {1, 10.0, true}, 0.0f);
    start.add(*net, 1.5, {1, 17.5, true}, 10.0f);
    const auto first = start.speed_at(0.01 + start.delay());
    const auto half = start.speed_at(0.75 + start.delay());
    check(first < 0.5f, "a train starting off keeps its speed near 0 at first");
    check(half > first && half < 10.0f, "and gains it smoothly");
    const auto between = start.at(*net, 0.75 + start.delay());
    check(between && between->offset > 10.0 && between->offset < 17.5, "between the two positions");
    // The drawing clock: a delay that changes (a package 0.3 s late moves
    // the measured interval) is caught up gradually, not jumped to.
    net::RemoteMotion clock;
    clock.add(*net, 0.0, {1, 10.0, true}, 10.0f);
    clock.add(*net, 1.5, {1, 25.0, true}, 10.0f);
    clock.tick(5.0);
    const double before_late = clock.delay();
    clock.add(*net, 3.3, {1, 43.0, true}, 10.0f);
    const double grown = clock.delay() - before_late;
    clock.tick(5.02);
    const auto drawn_a = clock.at(*net, 5.02);
    clock.tick(5.04);
    const auto drawn_b = clock.at(*net, 5.04);
    check(grown > 0.05, "a late package lengthens the delay");
    check(drawn_a && drawn_b && drawn_b->offset > drawn_a->offset, "the train still moves on");
    check(drawn_a && drawn_b && drawn_b->offset - drawn_a->offset > 0.02 * 10.0 * 0.85,
          "at no less than 90 % of its speed while the clock catches up");
    // A position out of turn (RTS sends one as a train stops) leaves the
    // interval alone; a server's TRAFFIC every 0.5 s sets it.
    net::RemoteMotion extra;
    extra.add(*net, 0.0, {1, 10.0, true}, 10.0f);
    extra.add(*net, 1.5, {1, 25.0, true}, 10.0f);
    extra.add(*net, 1.56, {1, 25.3, true}, 0.0f);
    check(near(extra.delay(), 1.5 + net::RemoteMotion::margin), "a position 0.06 s after the last keeps the interval");
    net::RemoteMotion traffic;
    for (int i = 0; i < 12; ++i) traffic.add(*net, 0.5 * i, {1, 10.0 + 2.0 * i, true}, 4.0f);
    check(traffic.delay() < 0.6 + net::RemoteMotion::margin, "TRAFFIC every 0.5 s: half a second behind");
    // A jump that the track does not join: put there once it is due.
    net::RemoteMotion jump;
    jump.add(*net, 0.0, {1, 10.0, true}, 0.0f);
    jump.add(*net, 1.5, {3, 50.0, true}, 0.0f);
    const auto before = jump.at(*net, 0.5 + jump.delay());
    const auto after = jump.at(*net, 1.6 + jump.delay());
    check(before && before->node == 1 && after && after->node == 3, "a jump waits, then puts the train there");

    // Timed positions (openrts_train_motion, 10 a second): drawn the delay
    // given behind, at the train's speed all along, every frame further on.
    net::RemoteMotion timed;
    timed.add(*net, 0.0, {1, 5.0, true}, 10.0f); // an RTS one first: started anew
    for (int k = 0; k <= 30; ++k) timed.add_timed(*net, 1.0 + 0.1 * k, {1, 10.0 + k * 1.0, true}, 10.0f, 0.0f);
    timed.set_timed_delay(0.2);
    check(timed.timed() && near(timed.delay(), 0.2), "timed positions: drawn 0.2 s behind");
    float timed_slowest = 100.0f, timed_fastest = 0.0f;
    double last_offset = -1.0;
    bool onwards = true;
    for (double t = 1.25; t < 4.0; t += 1.0 / 60.0) {
        timed.tick(t);
        const auto p = timed.at(*net, t);
        if (!p || p->offset < last_offset) onwards = false;
        if (p) last_offset = p->offset;
        const float v = timed.speed_at(t);
        timed_slowest = (std::min)(timed_slowest, v);
        timed_fastest = (std::max)(timed_fastest, v);
    }
    check(onwards, "timed positions: every frame further on");
    check(timed_slowest > 9.9f && timed_fastest < 10.1f, "timed positions: at the train's speed (" + std::to_string(timed_slowest) + ".." +
                                                          std::to_string(timed_fastest) + ")");
    const auto now_at = timed.at(*net, 3.5 + 0.2);
    check(now_at && near(now_at->offset, 35.0), "timed positions: where it was 0.2 s ago");
    // By UDP, 20 a second, every third one after the next (and some twice):
    // each goes to its place, the train drawn on as with them in order.
    net::RemoteMotion shuffled;
    for (int k = 0; k <= 60; ++k) {
        const int i = (k % 3 == 1 && k < 60) ? k + 1 : (k % 3 == 2) ? k - 1 : k;
        shuffled.add_timed(*net, 1.0 + 0.05 * i, {1, 10.0 + i * 0.5, true}, 10.0f, 0.0f);
        if (k % 7 == 0) shuffled.add_timed(*net, 1.0 + 0.05 * i, {1, 10.0 + i * 0.5, true}, 10.0f, 0.0f);
    }
    shuffled.set_timed_delay(0.1);
    double shuffled_last = -1.0;
    bool shuffled_on = true;
    for (double t = 1.2; t < 4.0; t += 1.0 / 60.0) {
        shuffled.tick(t);
        const auto p = shuffled.at(*net, t);
        if (!p || p->offset < shuffled_last) shuffled_on = false;
        if (p) shuffled_last = p->offset;
    }
    const auto shuffled_at = shuffled.at(*net, 3.5 + 0.1);
    check(shuffled_on && shuffled_at && near(shuffled_at->offset, 35.0), "late positions in their place: every frame further on, where it was");
    // Past the last one: on for half a second at most, slowing as it did,
    // never turned back.
    net::RemoteMotion braking;
    braking.add_timed(*net, 0.0, {1, 10.0, true}, 2.0f, -4.0f);
    braking.add_timed(*net, 0.1, {1, 10.2, true}, 1.6f, -4.0f);
    braking.set_timed_delay(0.2);
    const auto run_on = braking.at(*net, 0.1 + 0.2 + 2.0);
    check(run_on && run_on->offset >= 10.2 && run_on->offset < 10.2 + 1.6 * 0.5, "timed positions: run on slowing, not turned back");
    // An RTS position after them: the samples start anew, untimed.
    braking.add(*net, 5.0, {1, 12.0, true}, 0.0f);
    check(!braking.timed() && near(braking.delay(), 1.5 + net::RemoteMotion::margin), "an RTS position after them: untimed again");
    // A standing train's place from the server, then its owner's, 0.3 m
    // apart 0.03 s apart (two clocks): put there, not run at 15 m/s
    // (testers 2026-12-07: a part given back at a cut, its speed 10 m/s,
    // derailed against the other's train).
    for (const bool server_first : {true, false}) {
        net::RemoteMotion handed;
        if (server_first) {
            handed.add(*net, 0.0, {1, 10.0, true}, 0.0f);
            handed.add_timed(*net, 0.03, {1, 10.3, true}, 0.0f, 0.0f);
        } else {
            handed.add_timed(*net, 0.0, {1, 10.3, true}, 0.0f, 0.0f);
            handed.add(*net, 0.03, {1, 10.0, true}, 0.0f);
        }
        handed.set_timed_delay(0.1);
        float handed_fastest = 0.0f;
        for (double t = 0.0; t < 3.0; t += 0.005) {
            handed.tick(t);
            handed_fastest = (std::max)(handed_fastest, std::abs(handed.speed_at(t)));
        }
        check(handed_fastest < 0.5f, std::string("the server's place and its owner's apart: no speed drawn between (") +
                                         (server_first ? "server first, " : "owner first, ") + std::to_string(handed_fastest) + " m/s)");
    }
    // A train moving: the server's place and its owner's join as they did.
    net::RemoteMotion moving;
    moving.add(*net, 0.0, {1, 10.0, true}, 10.0f);
    moving.add_timed(*net, 0.1, {1, 11.0, true}, 10.0f, 0.0f);
    moving.add_timed(*net, 0.2, {1, 12.0, true}, 10.0f, 0.0f);
    moving.set_timed_delay(0.1);
    moving.tick(0.05 + 0.1);
    const auto moving_at = moving.at(*net, 0.05 + 0.1);
    check(moving_at && moving_at->offset > 10.1 && moving_at->offset < 10.9, "the server's place and its owner's along: drawn between");
}

// Our own train the other way: where it stands in RTS's terms, and back.
void own_position() {
    auto net = switch_track();
    formats::WagonDefinition car;
    car.length = 16.0f;
    car.mass = 50000.0f;
    simulation::Train train({{.definition = &car}, {.definition = &car}});
    check(train.place(*net, 1, 80.0, true), "a two-car train on the track");
    const auto pos = net::position_of(train);
    check(pos.has_value(), "its position in RTS's terms");
    if (!pos) return;
    check(pos->node == 1 && near(pos->offset, 80.0 - train.length()) && pos->direction == 0, "the rear end, facing along");
    check(pos->cars.size() == 2 && near(pos->cars[1].offset, 8.0) && pos->cars[0].offset > pos->cars[1].offset,
          "car middles counted from the rear end");
    net::SnapshotTrain record;
    net::TrainCar setup;
    setup.length = 16.0f;
    record.cars = {setup, setup};
    record.pos = *pos;
    const auto front = net::train_front(*net, record);
    check(front && front->node == 1 && near(front->offset, 80.0) && front->forward, "and back to the same front");
    // Turned: facing against the node.
    check(train.place(*net, 1, 30.0, false), "the train turned");
    const auto against = net::position_of(train);
    check(against && against->direction == 1 && near(against->offset, 30.0 + train.length()), "the rear end, facing against");
}

} // namespace


// A train speeding up and braking as a sender's 0.05 s steps move it, its
// motion every 0.1 s, the network 20..120 ms late: how smoothly is it drawn?
// Returns the largest change of the drawn speed between 60 Hz frames (m/s).
double motion_roughness(const bool accelerating, const double jitter, const bool print, double* saw = nullptr, double fps = 60.0,
                        double* shown = nullptr) {
    auto net = switch_track();
    net::RemoteMotion m;
    const TrackLocation start{1, 1.0, true};
    double x = 0.0, v = 8.0;
    double t_send = 0.0;
    std::uint32_t seed = 12345;
    const auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0; };
    struct Packet { double arrive, sent, x, v, a; };
    std::vector<Packet> wire;
    double a = 0.0;
    for (int step = 0; step < 160; ++step) {
        const double t = step * 0.05;
        if (accelerating) a = t < 2.0 ? 0.0 : t < 4.0 ? 1.0 : t < 5.0 ? 0.0 : -1.5;
        v += a * 0.05;
        x += v * 0.05;
        t_send = t + 0.05;
        // Its time in whole milliseconds, cut as an older sender did (0.35 s: 349).
        const double ms = std::floor(t_send * 1000.0 - 1e-9) / 1000.0;
        if (step % 2 == 1) wire.push_back({t_send + 0.02 + jitter * rnd(), shown ? ms : t_send, x, v, a});
    }
    std::sort(wire.begin(), wire.end(), [](const Packet& p, const Packet& q) { return p.arrive < q.arrive; });
    // TCP: in order of sending, each no earlier than the one before.
    std::sort(wire.begin(), wire.end(), [](const Packet& p, const Packet& q) { return p.sent < q.sent; });
    for (std::size_t i = 1; i < wire.size(); ++i) wire[i].arrive = (std::max)(wire[i].arrive, wire[i - 1].arrive);
    std::size_t next = 0;
    double late = 0.0, prev_d = 0.0, prev_v = 0.0, worst = 0.0, prev_dv = 0.0;
    bool have = false;
    int frame = 0;
    double prev_shown = 0.0;
    for (double now = 0.0; now < 7.5; now += 1.0 / fps, ++frame) {
        while (next < wire.size() && wire[next].arrive <= now) {
            const auto& p = wire[next++];
            simulation::TrackTraveller tr(*net, start.node, start.offset, start.forward);
            tr.move(p.x);
            const double base = 0.02; // the least delay
            m.add_timed(*net, p.sent + base, {tr.node(), tr.offset(), tr.forward()}, static_cast<float>(p.v), static_cast<float>(p.a));
            late = (std::max)(late * 0.995, now - p.sent - base);
            m.set_timed_delay(std::clamp(0.25 + late + 0.03, 0.25, 1.0));
        }
        if (m.empty()) continue;
        m.tick(now);
        const auto at = m.at(*net, now);
        if (!at) continue;
        const auto d = net::track_distance(*net, start, *at, 400.0);
        if (!d) continue;
        const double vel = (*d - prev_d) * fps;
        // The speed F5 and the sound get (RemoteMotion::speed_at).
        const double said = m.speed_at(now);
        if (shown && have && now > 1.0 && now < 7.0) *shown = (std::max)(*shown, std::abs(said - prev_shown));
        prev_shown = said;
        if (have && now > 1.0 && now < 7.0) {
            worst = (std::max)(worst, std::abs(vel - prev_v));
            // At a steady acceleration (drawn some 0.3 s behind): the speed
            // changes alike from frame to frame, no saw every 0.1 s.
            if (saw && ((now > 2.8 && now < 4.0) || (now > 5.8 && now < 7.0))) *saw = (std::max)(*saw, std::abs((vel - prev_v) - prev_dv));
            prev_dv = vel - prev_v;
            if (print && std::abs(vel - prev_v) > 0.02) std::cout << "  t " << now << " v " << vel << " jump " << vel - prev_v << '\n';
        }
        have = prev_d != 0.0 || *d != 0.0;
        prev_v = vel;
        prev_d = *d;
    }
    return worst;
}

// Speeding up and braking: drawn without a jerk at each package (testers
// 2026-11-30: smooth at a steady speed only).
void smooth_acceleration() {
    double saw = 0.0;
    const double worst = motion_roughness(true, 0.05, false, &saw);
    check(saw < 0.004 && worst < 0.04, "timed positions speeding up and braking: no jerk at each package (" + std::to_string(saw) + ", " +
                                           std::to_string(worst) + ")");
    check(motion_roughness(false, 0.1, false) < 0.01, "timed positions at a steady speed: smooth");
    // At 240 frames a second, the times cut to milliseconds: the speed F5
    // and the sound get changes by no more than the train's own from frame
    // to frame (1.5 m/s2: 0.006 m/s), with room.
    double shown = 0.0;
    (void)motion_roughness(true, 0.05, false, nullptr, 240.0, &shown);
    check(shown < 0.02, "the speed shown at 240 frames a second: no wobble (" + std::to_string(shown) + " m/s a frame)");
}

void motion_probe() {
    for (const double j : {0.0, 0.05, 0.1}) {
        std::cout << "jitter " << j << ": steady " << motion_roughness(false, j, false) << ", accelerating " << motion_roughness(true, j, false) << '\n';
    }
    motion_roughness(true, 0.0, true);
}

int main() {
    if (std::getenv("OPENRTS_MOTION_PROBE")) { motion_probe(); return 0; }
    distances();
    front();
    motion();
    smooth_acceleration();
    own_position();
    if (failures == 0) std::cout << "net world tests passed\n";
    return failures == 0 ? 0 : 1;
}
